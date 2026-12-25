// NSP native packet source extension.
use std::net::{IpAddr, Ipv4Addr, UdpSocket};
use std::num::Wrapping;
use std::sync::atomic::{AtomicBool, AtomicUsize};
use std::sync::{Arc, RwLock};
use std::thread::JoinHandle;
use std::{
  collections::BTreeMap,
  net::SocketAddr,
  sync::atomic::AtomicU32,
  time::{Duration, Instant},
};

use atomic::Ordering;
use futures::FutureExt;
use itertools::Itertools;
use rand::rngs::SmallRng;
use rand::{thread_rng, Rng, SeedableRng};
use tokio::sync::watch;
use tokio::{select, sync::mpsc};

use super::samples_utils::*;
use super::tx_multicasts::MEDIA_PORT;
use crate::device_server::TransferNotifier;
use crate::media_clock::async_clock_receiver_to_realtime;
use crate::ring_buffer::{ProxyToSamplesBuffer, RBOutput};
use crate::util::os::set_current_thread_realtime;
use crate::util::real_time_box_channel::RealTimeBoxReceiver;
use crate::util::thread::run_future_in_new_thread;
use crate::{
  common::Sample,
  media_clock::{ClockOverlay, MediaClock},
  net_utils::MTU,
  protocol::flows_control::FlowHandle,
};
use crate::{common::*, device_info::DeviceInfo};

pub const FPP_MIN: u16 = 2;
pub const FPP_MAX: u16 = 256;
pub const FPP_MAX_ADVERTISED: u16 = 32;
pub const MAX_FLOWS: u32 = 32;
pub const MAX_CHANNELS_IN_FLOW: u16 = 8;
pub const KEEPALIVE_TIMEOUT_SECONDS: Clock = 4;
pub const DISCONTINUITY_THRESHOLD_SAMPLES: usize = 192000;
const BUFFERED_SAMPLES_PER_CHANNEL: usize = 65536;
pub const SELECT_THRESHOLD: Duration = Duration::from_millis(100);
pub const PROCESS_EVENTS_INTERVAL: Duration = Duration::from_millis(33);
pub const MIN_SLEEP: Duration = Duration::from_millis(0); // to save CPU cycles, TODO: make it configurable via some "eco mode" flag
const PREPARE_ERROR_LOG_INTERVAL: Duration = Duration::from_secs(1);

// it's better to have the clock in the past than in the future - otherwise Dante devices receiving from us go mad and fart

#[cfg(test)]
mod native_packet_tests {
  use super::*;
  use crate::ring_buffer::OwnedBuffer;
  use crate::device_server::AtomicSample;
  struct Source { commits:Arc<AtomicUsize>, ready:bool }
  impl super::super::PacketSource for Source {
    fn prepare(&mut self,_:usize,ts:u64,frames:usize,mapping:&[Option<usize>],bytes:usize,out:&mut[u8])->Result<bool,super::super::PacketSourceError> {
      assert_eq!((ts,frames,bytes),(1000,32,3));assert_eq!(mapping,&[Some(0),Some(1)]);
      out.fill(0x33);Ok(self.ready)
    }
    fn commit(&mut self,_:usize){self.commits.fetch_add(1,Ordering::Relaxed);}
    fn remove(&mut self,_:usize){}
  }
  fn sender(ready:bool, connected:bool)->(FlowsTransmitterInternal<OwnedBuffer<AtomicSample>>,UdpSocket,Arc<AtomicUsize>) {
    let peer=UdpSocket::bind("127.0.0.1:0").unwrap();
    peer.set_read_timeout(Some(Duration::from_millis(30))).unwrap();
    let socket=UdpSocket::bind("127.0.0.1:0").unwrap();
    if connected {socket.connect(peer.local_addr().unwrap()).unwrap();}
    let (_,commands_receiver)=mpsc::channel(1);
    let (_,clock_recv)=crate::util::real_time_box_channel::channel(Box::new(None));
    let commits=Arc::new(AtomicUsize::new(0));
    let s=FlowsTransmitterInternal {
      commands_receiver,clock_recv,sample_rate:48000,
      flows:vec![Some(Flow{socket,channel_indices:vec![Some(0),Some(1)],next_ts:1000,fpp:32,bytes_per_sample:3,
        expires:None,expired:Arc::new(AtomicBool::new(false))})],clock:MediaClock::new(false),
      channels_sources:vec![],packet_source:Some(Box::new(Source{commits:commits.clone(),ready})),
      send_latency_samples:0,max_lag_samples:192,timestamp_shift:0,tx_source_bit_depth:32,
      current_timestamp:Arc::new(AtomicUsize::new(0)),on_transfer:None,diagnostics:TxDiagnostics::default(),
    };
    (s,peer,commits)
  }
  #[test]
  fn native_payload_reaches_udp_without_any_ring_and_commits_after_send() {
    let(mut s,peer,commits)=sender(true,true);
    let mut rng=SmallRng::seed_from_u64(1);s.transmit(&mut rng,1000,false);
    let mut bytes=[0u8;256];let n=peer.recv(&mut bytes).unwrap();
    assert_eq!(n,9+32*2*3);assert_eq!(&bytes[..9],&[2,0,0,0,0,0,0,3,232]);
    assert!(bytes[9..n].iter().all(|b|*b==0x33));
    assert_eq!(commits.load(Ordering::Relaxed),1);assert_eq!(s.flows[0].as_ref().unwrap().next_ts,1032);
  }
  #[test]
  fn native_unavailable_source_sends_nothing_and_does_not_consume() {
    let(mut s,peer,commits)=sender(false,true);
    s.transmit(&mut SmallRng::seed_from_u64(1),1000,false);
    assert!(peer.recv(&mut[0u8;256]).is_err());assert_eq!(commits.load(Ordering::Relaxed),0);
  }
  #[test]
  fn native_failed_socket_send_keeps_timestamp_and_source_cursor() {
    let(mut s,_,commits)=sender(true,false);
    s.transmit(&mut SmallRng::seed_from_u64(1),1000,false);
    assert_eq!(commits.load(Ordering::Relaxed),0);assert_eq!(s.flows[0].as_ref().unwrap().next_ts,1000);
    assert_eq!(s.diagnostics.send_errors,1);
  }
  #[test]
  fn native_prepare_error_keeps_flow_attached_and_recovers_with_rate_limited_logging() {
    struct FlakySource {
      fail_remaining: usize,
      commits: Arc<AtomicUsize>,
      removes: Arc<AtomicUsize>,
    }
    impl super::super::PacketSource for FlakySource {
      fn prepare(&mut self, _: usize, _: u64, _: usize, _: &[Option<usize>], _: usize, out: &mut [u8]) -> Result<bool, super::super::PacketSourceError> {
        if self.fail_remaining > 0 {
          self.fail_remaining -= 1;
          return Err(super::super::PacketSourceError::Recoverable("transient prepare fault".into()));
        }
        out.fill(0x5a);
        Ok(true)
      }
      fn commit(&mut self, _: usize) { self.commits.fetch_add(1, Ordering::Relaxed); }
      fn remove(&mut self, _: usize) { self.removes.fetch_add(1, Ordering::Relaxed); }
    }
    let peer = UdpSocket::bind("127.0.0.1:0").unwrap();
    peer.set_read_timeout(Some(Duration::from_millis(30))).unwrap();
    let socket = UdpSocket::bind("127.0.0.1:0").unwrap();
    socket.connect(peer.local_addr().unwrap()).unwrap();
    let (_, commands_receiver) = mpsc::channel(1);
    let (_, clock_recv) = crate::util::real_time_box_channel::channel(Box::new(None));
    let commits = Arc::new(AtomicUsize::new(0));
    let removes = Arc::new(AtomicUsize::new(0));
    let mut s = FlowsTransmitterInternal::<OwnedBuffer<AtomicSample>> {
      commands_receiver,
      clock_recv,
      sample_rate: 48000,
      flows: vec![Some(Flow {
        socket,
        channel_indices: vec![Some(0), Some(1)],
        next_ts: 1000,
        fpp: 32,
        bytes_per_sample: 3,
        expires: None,
        expired: Arc::new(AtomicBool::new(false)),
      })],
      clock: MediaClock::new(false),
      channels_sources: vec![],
      packet_source: Some(Box::new(FlakySource {
        fail_remaining: 3,
        commits: commits.clone(),
        removes: removes.clone(),
      })),
      send_latency_samples: 0,
      max_lag_samples: 192,
      timestamp_shift: 0,
      tx_source_bit_depth: 32,
      current_timestamp: Arc::new(AtomicUsize::new(0)),
      on_transfer: None,
      diagnostics: TxDiagnostics::default(),
    };
    let mut rng = SmallRng::seed_from_u64(1);
    for step in 0..3u64 {
      let now = 1000 + step * 32;
      s.transmit(&mut rng, now, false);
      let flow = s.flows[0].as_ref().unwrap();
      assert!(!flow.expired.load(Ordering::Acquire), "prepare error must not expire flow");
      assert_eq!(removes.load(Ordering::Relaxed), 0, "prepare error must not remove flow");
      assert_eq!(flow.next_ts, now + (32 - (now % 32)));
    }
    assert_eq!(s.diagnostics.prepare_errors, 3);
    assert_eq!(s.diagnostics.suppressed_prepare_errors, 2);
    assert_eq!(commits.load(Ordering::Relaxed), 0);

    // Once prepare succeeds again, the still-attached flow resumes sending immediately.
    let next_ts = s.flows[0].as_ref().unwrap().next_ts;
    s.transmit(&mut rng, next_ts, false);
    let mut bytes = [0u8; 256];
    let n = peer.recv(&mut bytes).unwrap();
    assert_eq!(n, 9 + 32 * 2 * 3);
    assert!(bytes[9..n].iter().all(|&b| b == 0x5a));
    assert_eq!(commits.load(Ordering::Relaxed), 1);
    assert_eq!(removes.load(Ordering::Relaxed), 0);
  }

  #[test]
  fn native_invalid_configuration_error_detaches_and_expires_only_offending_flow() {
    struct RejectFlowZero {
      commits: Arc<AtomicUsize>,
      removes: Arc<AtomicUsize>,
    }
    impl super::super::PacketSource for RejectFlowZero {
      fn prepare(
        &mut self,
        flow: usize,
        _: u64,
        _: usize,
        _: &[Option<usize>],
        _: usize,
        out: &mut [u8],
      ) -> Result<bool, super::super::PacketSourceError> {
        if flow == 0 {
          return Err(super::super::PacketSourceError::InvalidConfiguration(
            "invalid mapping".into(),
          ));
        }
        out.fill(0x42);
        Ok(true)
      }
      fn commit(&mut self, _: usize) {
        self.commits.fetch_add(1, Ordering::Relaxed);
      }
      fn remove(&mut self, _: usize) {
        self.removes.fetch_add(1, Ordering::Relaxed);
      }
    }
    let peer0 = UdpSocket::bind("127.0.0.1:0").unwrap();
    peer0.set_read_timeout(Some(Duration::from_millis(30))).unwrap();
    let sock0 = UdpSocket::bind("127.0.0.1:0").unwrap();
    sock0.connect(peer0.local_addr().unwrap()).unwrap();
    let peer1 = UdpSocket::bind("127.0.0.1:0").unwrap();
    peer1.set_read_timeout(Some(Duration::from_millis(30))).unwrap();
    let sock1 = UdpSocket::bind("127.0.0.1:0").unwrap();
    sock1.connect(peer1.local_addr().unwrap()).unwrap();
    let (_, commands_receiver) = mpsc::channel(1);
    let (_, clock_recv) = crate::util::real_time_box_channel::channel(Box::new(None));
    let commits = Arc::new(AtomicUsize::new(0));
    let removes = Arc::new(AtomicUsize::new(0));
    let mut s = FlowsTransmitterInternal::<OwnedBuffer<AtomicSample>> {
      commands_receiver,
      clock_recv,
      sample_rate: 48000,
      flows: vec![
        Some(Flow {
          socket: sock0,
          channel_indices: vec![Some(0), Some(1)],
          next_ts: 1000,
          fpp: 32,
          bytes_per_sample: 3,
          expires: None,
          expired: Arc::new(AtomicBool::new(false)),
        }),
        Some(Flow {
          socket: sock1,
          channel_indices: vec![Some(0), Some(1)],
          next_ts: 1000,
          fpp: 32,
          bytes_per_sample: 3,
          expires: None,
          expired: Arc::new(AtomicBool::new(false)),
        }),
      ],
      clock: MediaClock::new(false),
      channels_sources: vec![],
      packet_source: Some(Box::new(RejectFlowZero {
        commits: commits.clone(),
        removes: removes.clone(),
      })),
      send_latency_samples: 0,
      max_lag_samples: 192,
      timestamp_shift: 0,
      tx_source_bit_depth: 32,
      current_timestamp: Arc::new(AtomicUsize::new(0)),
      on_transfer: None,
      diagnostics: TxDiagnostics::default(),
    };
    let mut rng = SmallRng::seed_from_u64(1);
    s.transmit(&mut rng, 1000, false);

    assert!(s.flows[0].as_ref().unwrap().expired.load(Ordering::Acquire));
    assert!(!s.flows[1].as_ref().unwrap().expired.load(Ordering::Acquire));
    assert_eq!(removes.load(Ordering::Relaxed), 1);
    assert!(peer0.recv(&mut [0u8; 256]).is_err());
    let mut bytes = [0u8; 256];
    let n = peer1.recv(&mut bytes).unwrap();
    assert_eq!(n, 9 + 32 * 2 * 3);
    assert!(bytes[9..n].iter().all(|&b| b == 0x42));
    assert_eq!(commits.load(Ordering::Relaxed), 1);
  }

  #[test]
  fn set_channels_validates_mapping_and_pauses_empty_flow() {
    struct CountingSource {
      prepares: Arc<AtomicUsize>,
      removes: Arc<AtomicUsize>,
    }
    impl super::super::PacketSource for CountingSource {
      fn prepare(
        &mut self,
        _: usize,
        _: u64,
        _: usize,
        channels: &[Option<usize>],
        _: usize,
        out: &mut [u8],
      ) -> Result<bool, super::super::PacketSourceError> {
        assert!(!channels.is_empty(), "empty paused flow must never invoke prepare");
        self.prepares.fetch_add(1, Ordering::Relaxed);
        out.fill(0x21);
        Ok(true)
      }
      fn commit(&mut self, _: usize) {}
      fn remove(&mut self, _: usize) {
        self.removes.fetch_add(1, Ordering::Relaxed);
      }
    }
    let rt = tokio::runtime::Builder::new_current_thread().enable_all().build().unwrap();
    rt.block_on(async {
      let prepares = Arc::new(AtomicUsize::new(0));
      let removes = Arc::new(AtomicUsize::new(0));
      let mut harness = LoopbackTransmitterHarness::new(
        48000,
        2,
        Box::new(CountingSource { prepares: prepares.clone(), removes: removes.clone() }),
      );
      let peer = UdpSocket::bind("127.0.0.1:0").unwrap();
      peer.set_read_timeout(Some(Duration::from_millis(30))).unwrap();
      let idx = harness
        .add_unicast_flow(peer.local_addr().unwrap().port(), vec![Some(0), Some(1)], 32)
        .await
        .unwrap();
      let handle = harness.flow_handle(idx).unwrap();
      harness.set_flow_next_ts(idx, 1000);

      // Out-of-range channel index must be rejected with InvalidInput.
      let err = harness.set_channels(handle, vec![Some(0), Some(2)]).await.unwrap_err();
      assert_eq!(err.kind(), std::io::ErrorKind::InvalidInput);
      // More than MAX_CHANNELS_IN_FLOW must be rejected with InvalidInput.
      let err = harness
        .set_channels(handle, vec![Some(0); MAX_CHANNELS_IN_FLOW as usize + 1])
        .await
        .unwrap_err();
      assert_eq!(err.kind(), std::io::ErrorKind::InvalidInput);

      // Empty mapping is accepted as paused: removes flow from source and skips prepare/send.
      harness.set_channels(handle, vec![]).await.unwrap();
      assert_eq!(removes.load(Ordering::Relaxed), 2); // 1 on AddFlow + 1 on SetChannels
      harness.transmit(1000);
      assert_eq!(prepares.load(Ordering::Relaxed), 0);
      assert!(peer.recv(&mut [0u8; 256]).is_err());
      assert_eq!(harness.flow_expired(idx), Some(false));

      // Restoring a valid mapping resumes transmission cleanly.
      harness.set_channels(handle, vec![Some(0), Some(1)]).await.unwrap();
      harness.set_flow_next_ts(idx, 1032);
      harness.transmit(1032);
      assert_eq!(prepares.load(Ordering::Relaxed), 1);
      let mut bytes = [0u8; 256];
      let n = peer.recv(&mut bytes).unwrap();
      assert_eq!(n, 9 + 32 * 2 * 3);
      assert!(bytes[9..n].iter().all(|&b| b == 0x21));
    });
  }

  #[test]
  fn native_multiflow_catchup_schedules_in_timestamp_order() {
    use std::sync::Mutex;
    struct TraceSource { events: Arc<Mutex<Vec<(usize, u64)>>> }
    impl super::super::PacketSource for TraceSource {
      fn prepare(&mut self, flow: usize, ts: u64, _frames: usize, _mapping: &[Option<usize>], _bytes: usize, out: &mut [u8]) -> Result<bool, super::super::PacketSourceError> {
        self.events.lock().unwrap().push((flow, ts));
        out.fill(0x22);
        Ok(true)
      }
      fn commit(&mut self, _flow: usize) {}
      fn remove(&mut self, _flow: usize) {}
    }
    let peer0 = UdpSocket::bind("127.0.0.1:0").unwrap();
    let sock0 = UdpSocket::bind("127.0.0.1:0").unwrap();
    sock0.connect(peer0.local_addr().unwrap()).unwrap();
    let peer1 = UdpSocket::bind("127.0.0.1:0").unwrap();
    let sock1 = UdpSocket::bind("127.0.0.1:0").unwrap();
    sock1.connect(peer1.local_addr().unwrap()).unwrap();
    let (_, commands_receiver) = mpsc::channel(1);
    let (_, clock_recv) = crate::util::real_time_box_channel::channel(Box::new(None));
    let events = Arc::new(Mutex::new(Vec::new()));
    let mut s = FlowsTransmitterInternal::<OwnedBuffer<AtomicSample>> {
      commands_receiver,
      clock_recv,
      sample_rate: 48000,
      flows: vec![
        Some(Flow {
          socket: sock0,
          channel_indices: (0..8).map(Some).collect(),
          next_ts: 48,
          fpp: 48,
          bytes_per_sample: 3,
          expires: None,
          expired: Arc::new(AtomicBool::new(false)),
        }),
        Some(Flow {
          socket: sock1,
          channel_indices: (8..12).map(Some).collect(),
          next_ts: 48,
          fpp: 48,
          bytes_per_sample: 3,
          expires: None,
          expired: Arc::new(AtomicBool::new(false)),
        }),
      ],
      clock: MediaClock::new(false),
      channels_sources: vec![],
      packet_source: Some(Box::new(TraceSource { events: events.clone() })),
      send_latency_samples: 0,
      max_lag_samples: 192,
      timestamp_shift: 0,
      tx_source_bit_depth: 32,
      current_timestamp: Arc::new(AtomicUsize::new(0)),
      on_transfer: None,
      diagnostics: TxDiagnostics::default(),
    };
    let mut rng = SmallRng::seed_from_u64(1);
    s.transmit(&mut rng, 96, false);
    assert_eq!(*events.lock().unwrap(), vec![(0, 48), (1, 48), (0, 96), (1, 96)]);
    assert_eq!(s.flows[0].as_ref().unwrap().next_ts, 144);
    assert_eq!(s.flows[1].as_ref().unwrap().next_ts, 144);
  }

  #[test]
  fn native_multiflow_catchup_skips_paused_flow_and_schedules_healthy_flows_in_timestamp_order() {
    use std::sync::Mutex;
    struct TraceSource {
      events: Arc<Mutex<Vec<(usize, u64)>>>,
    }
    impl super::super::PacketSource for TraceSource {
      fn prepare(
        &mut self,
        flow: usize,
        ts: u64,
        _frames: usize,
        mapping: &[Option<usize>],
        _bytes: usize,
        out: &mut [u8],
      ) -> Result<bool, super::super::PacketSourceError> {
        assert!(!mapping.is_empty(), "paused flow must never be selected or prepared");
        self.events.lock().unwrap().push((flow, ts));
        out.fill(0x33);
        Ok(true)
      }
      fn commit(&mut self, _flow: usize) {}
      fn remove(&mut self, _flow: usize) {}
    }
    let peer0 = UdpSocket::bind("127.0.0.1:0").unwrap();
    peer0.set_read_timeout(Some(Duration::from_millis(30))).unwrap();
    let sock0 = UdpSocket::bind("127.0.0.1:0").unwrap();
    sock0.connect(peer0.local_addr().unwrap()).unwrap();
    let peer1 = UdpSocket::bind("127.0.0.1:0").unwrap();
    peer1.set_read_timeout(Some(Duration::from_millis(200))).unwrap();
    let sock1 = UdpSocket::bind("127.0.0.1:0").unwrap();
    sock1.connect(peer1.local_addr().unwrap()).unwrap();
    let peer2 = UdpSocket::bind("127.0.0.1:0").unwrap();
    peer2.set_read_timeout(Some(Duration::from_millis(200))).unwrap();
    let sock2 = UdpSocket::bind("127.0.0.1:0").unwrap();
    sock2.connect(peer2.local_addr().unwrap()).unwrap();
    let (_, commands_receiver) = mpsc::channel(1);
    let (_, clock_recv) = crate::util::real_time_box_channel::channel(Box::new(None));
    let events = Arc::new(Mutex::new(Vec::new()));
    let mut s = FlowsTransmitterInternal::<OwnedBuffer<AtomicSample>> {
      commands_receiver,
      clock_recv,
      sample_rate: 48000,
      flows: vec![
        Some(Flow {
          socket: sock0,
          channel_indices: vec![],
          // Earlier timestamp than both healthy flows; must be filtered out during selection.
          next_ts: 0,
          fpp: 48,
          bytes_per_sample: 3,
          expires: None,
          expired: Arc::new(AtomicBool::new(false)),
        }),
        Some(Flow {
          socket: sock1,
          channel_indices: vec![Some(0), Some(1)],
          next_ts: 48,
          fpp: 48,
          bytes_per_sample: 3,
          expires: None,
          expired: Arc::new(AtomicBool::new(false)),
        }),
        Some(Flow {
          socket: sock2,
          channel_indices: vec![Some(2), Some(3)],
          next_ts: 48,
          fpp: 48,
          bytes_per_sample: 3,
          expires: None,
          expired: Arc::new(AtomicBool::new(false)),
        }),
      ],
      clock: MediaClock::new(false),
      channels_sources: vec![],
      packet_source: Some(Box::new(TraceSource { events: events.clone() })),
      send_latency_samples: 0,
      max_lag_samples: 192,
      timestamp_shift: 0,
      tx_source_bit_depth: 32,
      current_timestamp: Arc::new(AtomicUsize::new(0)),
      on_transfer: None,
      diagnostics: TxDiagnostics::default(),
    };
    let mut rng = SmallRng::seed_from_u64(1);
    s.transmit(&mut rng, 96, false);

    assert_eq!(*events.lock().unwrap(), vec![(1, 48), (2, 48), (1, 96), (2, 96)]);
    assert!(!s.flows[0].as_ref().unwrap().expired.load(Ordering::Acquire));
    assert_eq!(s.flows[0].as_ref().unwrap().next_ts, 144);
    assert_eq!(s.flows[1].as_ref().unwrap().next_ts, 144);
    assert_eq!(s.flows[2].as_ref().unwrap().next_ts, 144);
    assert!(peer0.recv(&mut [0u8; 512]).is_err());
    for peer in [&peer1, &peer2] {
      for _ in 0..2 {
        let mut buf = [0u8; 512];
        let n = peer.recv(&mut buf).unwrap();
        assert_eq!(n, 9 + 48 * 2 * 3);
        assert!(buf[9..n].iter().all(|&b| b == 0x33));
      }
    }
  }

  #[test]
  fn set_channels_active_flow_updates_in_place_without_remove_or_ts_reset() {
    use std::sync::Mutex;
    struct RecordingSource {
      prepares: Arc<Mutex<Vec<(usize, u64, Vec<Option<usize>>)>>>,
      removes: Arc<AtomicUsize>,
    }
    impl super::super::PacketSource for RecordingSource {
      fn prepare(
        &mut self,
        flow: usize,
        ts: u64,
        _frames: usize,
        channels: &[Option<usize>],
        _bytes: usize,
        out: &mut [u8],
      ) -> Result<bool, super::super::PacketSourceError> {
        self.prepares.lock().unwrap().push((flow, ts, channels.to_vec()));
        let fill = channels.first().and_then(|c| *c).map_or(0x10, |c| 0x40 + c as u8);
        out.fill(fill);
        Ok(true)
      }
      fn commit(&mut self, _flow: usize) {}
      fn remove(&mut self, _flow: usize) {
        self.removes.fetch_add(1, Ordering::Relaxed);
      }
    }

    let rt = tokio::runtime::Builder::new_current_thread().enable_all().build().unwrap();
    rt.block_on(async {
      let prepares = Arc::new(Mutex::new(Vec::new()));
      let removes = Arc::new(AtomicUsize::new(0));
      let mut harness = LoopbackTransmitterHarness::new(
        48000,
        4,
        Box::new(RecordingSource { prepares: prepares.clone(), removes: removes.clone() }),
      );
      let peer = UdpSocket::bind("127.0.0.1:0").unwrap();
      peer.set_read_timeout(Some(Duration::from_millis(50))).unwrap();
      let idx = harness
        .add_unicast_flow(peer.local_addr().unwrap().port(), vec![Some(0), Some(1)], 48)
        .await
        .unwrap();
      let handle = harness.flow_handle(idx).unwrap();
      assert_eq!(removes.load(Ordering::Relaxed), 1); // 1 on AddFlow

      // Prime first packet at ts=1000 so flow advances to next_ts=1048.
      harness.set_flow_next_ts(idx, 1000);
      harness.transmit(1000);
      let mut buf = [0u8; 2048];
      let n = peer.recv(&mut buf).unwrap();
      assert_eq!(n, 9 + 48 * 2 * 3);
      assert!(buf[9..n].iter().all(|&b| b == 0x40));

      // Live non-empty channel edit on an active flow must NOT call remove() or reset next_ts.
      harness
        .set_channels(handle, vec![Some(2), Some(3), Some(0)])
        .await
        .unwrap();
      assert_eq!(removes.load(Ordering::Relaxed), 1, "active non-empty SetChannels must not call remove");

      // Next transmit must run at continuous ts=1048 with the new 3-channel mapping immediately.
      harness.transmit(1048);
      let n = peer.recv(&mut buf).unwrap();
      assert_eq!(n, 9 + 48 * 3 * 3);
      assert!(buf[9..n].iter().all(|&b| b == 0x42));

      let log = prepares.lock().unwrap().clone();
      assert_eq!(
        log,
        vec![
          (idx, 1000, vec![Some(0), Some(1)]),
          (idx, 1048, vec![Some(2), Some(3), Some(0)]),
        ]
      );

      // Resuscitating an expired flow with non-empty SetChannels MUST still call remove().
      let expired_time = Instant::now() + Duration::from_secs(KEEPALIVE_TIMEOUT_SECONDS as u64 + 1);
      harness.poll_keepalives(expired_time);
      assert_eq!(harness.flow_expired(idx), Some(true));
      harness.set_channels(handle, vec![Some(1), Some(2)]).await.unwrap();
      assert_eq!(
        removes.load(Ordering::Relaxed),
        2,
        "resuscitating an expired flow must call remove before resuscitation"
      );
      assert_eq!(harness.flow_expired(idx), Some(false));
    });
  }

  #[test]
  fn set_channels_after_failed_send_retries_same_ts_with_new_mapping_without_remove() {
    use std::sync::Mutex;
    struct RecordingSource {
      prepares: Arc<Mutex<Vec<(usize, u64, Vec<Option<usize>>)>>>,
      commits: Arc<AtomicUsize>,
      removes: Arc<AtomicUsize>,
    }
    impl super::super::PacketSource for RecordingSource {
      fn prepare(
        &mut self,
        flow: usize,
        ts: u64,
        _frames: usize,
        channels: &[Option<usize>],
        _bytes: usize,
        out: &mut [u8],
      ) -> Result<bool, super::super::PacketSourceError> {
        self.prepares.lock().unwrap().push((flow, ts, channels.to_vec()));
        let fill = channels.first().and_then(|c| *c).map_or(0x10, |c| 0x50 + c as u8);
        out.fill(fill);
        Ok(true)
      }
      fn commit(&mut self, _flow: usize) {
        self.commits.fetch_add(1, Ordering::Relaxed);
      }
      fn remove(&mut self, _flow: usize) {
        self.removes.fetch_add(1, Ordering::Relaxed);
      }
    }

    let (_, commands_receiver) = mpsc::channel(1);
    let (_, clock_recv) = crate::util::real_time_box_channel::channel(Box::new(None));
    let prepares = Arc::new(Mutex::new(Vec::new()));
    let commits = Arc::new(AtomicUsize::new(0));
    let removes = Arc::new(AtomicUsize::new(0));

    // Unconnected socket causes send() to fail (simulating transient UDP send failure).
    let failing_sock = UdpSocket::bind("127.0.0.1:0").unwrap();
    let mut s = FlowsTransmitterInternal::<OwnedBuffer<AtomicSample>> {
      commands_receiver,
      clock_recv,
      sample_rate: 48000,
      flows: vec![Some(Flow {
        socket: failing_sock,
        channel_indices: vec![Some(0), Some(1)],
        next_ts: 2000,
        fpp: 48,
        bytes_per_sample: 3,
        expires: None,
        expired: Arc::new(AtomicBool::new(false)),
      })],
      clock: MediaClock::new(false),
      channels_sources: vec![],
      packet_source: Some(Box::new(RecordingSource {
        prepares: prepares.clone(),
        commits: commits.clone(),
        removes: removes.clone(),
      })),
      send_latency_samples: 0,
      max_lag_samples: 192,
      timestamp_shift: 0,
      tx_source_bit_depth: 32,
      current_timestamp: Arc::new(AtomicUsize::new(0)),
      on_transfer: None,
      diagnostics: TxDiagnostics::default(),
    };
    let mut rng = SmallRng::seed_from_u64(1);
    s.transmit(&mut rng, 2000, false);
    assert_eq!(commits.load(Ordering::Relaxed), 0);
    assert_eq!(s.flows[0].as_ref().unwrap().next_ts, 2000);

    // Connect socket so retry succeeds, then apply live non-empty SetChannels.
    let peer = UdpSocket::bind("127.0.0.1:0").unwrap();
    peer.set_read_timeout(Some(Duration::from_millis(50))).unwrap();
    s.flows[0].as_ref().unwrap().socket.connect(peer.local_addr().unwrap()).unwrap();

    assert!(s.handle_command(Command::SetChannels {
      index: 0,
      channel_indices: vec![Some(2), Some(3)],
    }));
    assert_eq!(removes.load(Ordering::Relaxed), 0);
    assert_eq!(s.flows[0].as_ref().unwrap().next_ts, 2000);

    s.transmit(&mut rng, 2000, false);
    assert_eq!(commits.load(Ordering::Relaxed), 1);
    assert_eq!(s.flows[0].as_ref().unwrap().next_ts, 2048);
    let mut buf = [0u8; 2048];
    let n = peer.recv(&mut buf).unwrap();
    assert_eq!(n, 9 + 48 * 2 * 3);
    assert!(buf[9..n].iter().all(|&b| b == 0x52));
    assert_eq!(
      *prepares.lock().unwrap(),
      vec![
        (0, 2000, vec![Some(0), Some(1)]),
        (0, 2000, vec![Some(2), Some(3)]),
      ]
    );
  }
}

pub type SamplesRequestCallback = Box<dyn FnMut(Clock, usize, &mut [Sample]) + Send + 'static>;

struct Flow {
  socket: UdpSocket,
  channel_indices: Vec<Option<usize>>,
  next_ts: LongClock,
  fpp: usize,
  bytes_per_sample: usize,
  expires: Option<Instant>,
  expired: Arc<AtomicBool>,
}

impl Flow {
  fn bootstrap_next_ts(&mut self, now: LongClock) {
    let remainder = now % (self.fpp as LongClock);
    self.next_ts = now.wrapping_add(self.fpp as LongClock - remainder);
  }
  fn keep_alive(&mut self, now: Instant) {
    self.expires.as_mut().map(|expires| {
      *expires = now + Duration::from_secs(KEEPALIVE_TIMEOUT_SECONDS as u64);
    });
  }
  fn poll_keepalives(&mut self, now: Instant) -> u64 {
    if self.expires.is_none() {
      return 0;
    }
    let mut received = 0;
    let mut buffer = [0u8; MTU];
    // Drain a bounded batch even while the media clock is unavailable.
    // The connected socket restricts incoming datagrams to the negotiated peer.
    for _ in 0..64 {
      match self.socket.recv(&mut buffer) {
        Ok(_) => {
          self.keep_alive(now);
          received += 1;
        }
        Err(e) if e.kind() == std::io::ErrorKind::WouldBlock => break,
        Err(e) => {
          warn!("keepalive receive failed from {:?}: {e}", self.socket.peer_addr().ok());
          break;
        }
      }
    }
    if self.expires.is_some_and(|expires| now > expires) && !self.expired.swap(true, Ordering::AcqRel) {
      info!(
        "flow dst {:?} expired (no keepalives received on monotonic timer)",
        self.socket.peer_addr().ok()
      );
    }
    received
  }
}

#[derive(Debug)]
enum Command {
  NoOp,
  Shutdown,
  AddFlow {
    index: usize,
    socket: UdpSocket,
    channel_indices: Vec<Option<usize>>,
    fpp: usize,
    bytes_per_sample: usize,
    needs_keepalives: bool,
    expired: Arc<AtomicBool>,
  },
  RemoveFlow {
    index: usize,
  },
  SetChannels {
    index: usize,
    channel_indices: Vec<Option<usize>>,
  },
}

struct FlowsTransmitterInternal<P: ProxyToSamplesBuffer> {
  commands_receiver: mpsc::Receiver<Command>,
  clock_recv: RealTimeBoxReceiver<Option<ClockOverlay>>,
  sample_rate: u32,
  flows: Vec<Option<Flow>>,
  clock: MediaClock,
  channels_sources: Vec<RBOutput<Sample, P>>,
  packet_source: Option<Box<dyn super::PacketSource>>,
  send_latency_samples: usize,
  max_lag_samples: usize,
  timestamp_shift: ClockDiff,
  tx_source_bit_depth: u8,
  current_timestamp: Arc<AtomicUsize>,
  on_transfer: Option<TransferNotifier>,
  diagnostics: TxDiagnostics,
  //callback: SamplesRequestCallback,
}

#[derive(Default)]
struct TxDiagnostics {
  packets: u64,
  send_errors: u64,
  prepare_errors: u64,
  last_prepare_error_log: Option<Instant>,
  suppressed_prepare_errors: u64,
  keepalives: u64,
  last_send: Option<Instant>,
  max_gap: Duration,
}

impl<P: ProxyToSamplesBuffer> FlowsTransmitterInternal<P> {
  #[inline(always)]
  fn should_dither(&self, output_bit_depth: u8) -> bool {
    self.tx_source_bit_depth > output_bit_depth
  }

  fn now(&self) -> Option<LongClock> {
    self.clock.now_in_timebase(self.sample_rate as u64)
  }

  #[inline(always)]
  fn transmit(&mut self, dither_rng: &mut SmallRng, now: LongClock, _process_events: bool) {
    let mut tmp_samples = [0 as Sample; FPP_MAX as usize];
    let mut pbuff = [0u8; MTU];
    let sample_rate = self.sample_rate;
    let max_awake_time_samples = (self.sample_rate / 200) as ClockDiff;
    let max_lag_samples = self.max_lag_samples;
    let mut iterations = 0;
    let mut max_missing_samples = 0;
    let dither_16 = self.should_dither(16);
    let dither_24 = self.should_dither(24);
    if let Some(source) = self.packet_source.as_mut() { source.poll(); }
    for (flow_index, flow) in self.flows.iter_mut().enumerate().filter_map(|(i, f)| f.as_mut().map(|f|(i,f))) {
      if flow.expired.load(Ordering::Relaxed) {
        if let Some(source) = self.packet_source.as_mut() { source.remove(flow_index); }
        continue;
      }
      if flow.channel_indices.is_empty() {
        flow.bootstrap_next_ts(now);
        continue;
      }
      let lag = wrapped_diff(now as Clock, flow.next_ts as Clock);
      if lag > max_lag_samples as ClockDiff {
        error!("tx lag of {} samples detected, or media clock jumped, dropout occurs!", lag);
        flow.bootstrap_next_ts(now);
      }
      if lag < -(DISCONTINUITY_THRESHOLD_SAMPLES as ClockDiff) {
        error!("media clock jumped: {}", lag);
        flow.bootstrap_next_ts(now);
      }
    }
    let mut blocked_mask: u32 = 0;
    loop {
      let mut next_flow: Option<(usize, Clock)> = None;
      for (flow_index, flow) in self.flows.iter().enumerate().filter_map(|(i, f)| f.as_ref().map(|f| (i, f))) {
        if flow_index < 32 && (blocked_mask & (1u32 << flow_index)) != 0 {
          continue;
        }
        if flow.expired.load(Ordering::Relaxed) || flow.channel_indices.is_empty() {
          continue;
        }
        let ts = flow.next_ts as Clock;
        if wrapped_diff(now as Clock, ts) < 0 {
          continue;
        }
        let is_earlier = match next_flow {
          None => true,
          Some((_, best_ts)) => wrapped_diff(best_ts, ts) > 0,
        };
        if is_earlier {
          next_flow = Some((flow_index, ts));
        }
      }
      let Some((flow_index, _)) = next_flow else {
        break;
      };
      let flow = self.flows[flow_index].as_mut().unwrap();
      let channels_in_flow = flow.channel_indices.len();
      let stride = channels_in_flow * flow.bytes_per_sample;
      pbuff[9..9 + stride * flow.fpp].fill(0);
      pbuff[0] = 2u8; // ???
      let packet_ts = flow.next_ts;
      let seconds = packet_ts / (sample_rate as LongClock);
      let subsec_samples = packet_ts % (sample_rate as LongClock);
      pbuff[1..5].copy_from_slice(&(seconds as u32).to_be_bytes());
      pbuff[5..9].copy_from_slice(&(subsec_samples as u32).to_be_bytes());
      let start_ts = (flow.next_ts as Clock).wrapping_add_signed(self.timestamp_shift);
      if let Some(source) = self.packet_source.as_mut() {
        match source.prepare(flow_index, flow.next_ts, flow.fpp, &flow.channel_indices, flow.bytes_per_sample,
                             &mut pbuff[9..9 + stride * flow.fpp]) {
          Ok(true) => {},
          Ok(false) => {
            flow.bootstrap_next_ts(now);
            if flow_index < 32 { blocked_mask |= 1u32 << flow_index; }
            continue;
          },
          Err(super::PacketSourceError::Recoverable(error)) => {
            self.diagnostics.prepare_errors += 1;
            let log_now = Instant::now();
            if self
              .diagnostics
              .last_prepare_error_log
              .is_none_or(|last| log_now.duration_since(last) >= PREPARE_ERROR_LOG_INTERVAL)
            {
              let suppressed = std::mem::take(&mut self.diagnostics.suppressed_prepare_errors);
              if suppressed > 0 {
                error!("native packet source failed (suppressed {suppressed} similar errors): {error}");
              } else {
                error!("native packet source failed: {error}");
              }
              self.diagnostics.last_prepare_error_log = Some(log_now);
            } else {
              self.diagnostics.suppressed_prepare_errors += 1;
            }
            flow.bootstrap_next_ts(now);
            if flow_index < 32 { blocked_mask |= 1u32 << flow_index; }
            continue;
          }
          Err(super::PacketSourceError::InvalidConfiguration(error)) => {
            error!(
              "native packet source rejected invalid flow configuration (flow={flow_index}): {error}"
            );
            source.remove(flow_index);
            flow.expired.store(true, Ordering::Release);
            if flow_index < 32 { blocked_mask |= 1u32 << flow_index; }
            continue;
          }
        }
      } else {
        for (index_in_flow, &ch_opt) in flow.channel_indices.iter().enumerate() {
          if let Some(ch_index) = ch_opt {
            //(self.callback)(flow.next_ts, ch_index, &mut tmp_samples[0..flow.fpp]);
            // TODO remove not really necessary copy to tmp_samples, write_*_samples could read directly from ring buffer
            let r =
              self.channels_sources[ch_index].read_at(start_ts as usize, &mut tmp_samples[0..flow.fpp]);
            if r.useful_start_index != 0 || r.useful_end_index != flow.fpp {
              /* error!(
                  "didn't have enough samples, transmitting silence. {} {}",
                  r.useful_start_index,
                  flow.fpp - r.useful_end_index
              ); */

              tmp_samples[0..r.useful_start_index].fill(0);
              tmp_samples[r.useful_end_index..].fill(0);

              let missing_samples = r.useful_start_index + flow.fpp - r.useful_end_index;
              max_missing_samples = max_missing_samples.max(missing_samples);
            }
            let start = 9 + index_in_flow * flow.bytes_per_sample;
            let samples = &tmp_samples[0..flow.fpp];
            match flow.bytes_per_sample {
              2 => write_s16_samples::<_, SmallRng>(
                samples,
                &mut pbuff,
                start,
                stride,
                if dither_16 { Some(dither_rng) } else { None },
              ),
              3 => write_s24_samples::<_, SmallRng>(
                samples,
                &mut pbuff,
                start,
                stride,
                if dither_24 { Some(dither_rng) } else { None },
              ),
              4 => write_s32_samples::<_, SmallRng>(samples, &mut pbuff, start, stride, None),
              other => {
                error!("BUG: unsupported bytes per sample {}", other);
              }
            }
          }
        }
      } // legacy ring source
      let to_send = 9 + stride * flow.fpp;
      if let Ok(written) = flow.socket.send(&pbuff[0..to_send]) {
        if written == to_send {
          let sent = Instant::now();
          if let Some(previous) = self.diagnostics.last_send {
            self.diagnostics.max_gap = self.diagnostics.max_gap.max(sent - previous);
          }
          self.diagnostics.last_send = Some(sent);
          self.diagnostics.packets += 1;
          if let Some(source) = self.packet_source.as_mut() { source.commit(flow_index); }
          flow.next_ts = flow.next_ts.wrapping_add(flow.fpp.try_into().unwrap());
        } else {
          self.diagnostics.send_errors += 1;
          warn!("written {written}, should have {to_send}");
        }
      } else {
        self.diagnostics.send_errors += 1;
        warn!("send returned error");
        // Native source retains this exact payload/cursor for the next wake.
        if self.packet_source.is_some() && flow_index < 32 {
          blocked_mask |= 1u32 << flow_index;
        }
      }
      iterations += 1;
      if (iterations % 16) == 0 {
        if let Some(real_now) = self.clock.wrapping_now_in_timebase(self.sample_rate as u64) {
          let diff = wrapped_diff(real_now.try_into().unwrap(), now as Clock);
          if diff > max_awake_time_samples {
            warn!("blocked for {diff} samples, yielding to avoid CPU lockup");
            std::thread::sleep(Duration::from_micros(2000));
            return;
          }
        }
      }
    }
  }

  async fn run(&mut self, mut start_time_rx: Option<tokio::sync::oneshot::Receiver<Clock>>) {
    let sample_rate = self.sample_rate;
    let process_events_interval = (sample_rate / 30) as Clock;
    let mut dither_rng = SmallRng::from_rng(rand::thread_rng()).unwrap();

    if let Some(rx) = &mut start_time_rx {
      match rx.await {
        Ok(start_time) => {
          self.timestamp_shift = (0 as ClockDiff)
            .wrapping_sub_unsigned(start_time)
            .wrapping_sub_unsigned(self.send_latency_samples.try_into().unwrap());
        }
        Err(e) => {
          error!("unable to get start timestamp for ring buffer output: {e:?}");
          return;
        }
      }
    }

    let now = loop {
      if let Some(source) = self.packet_source.as_mut() { source.poll(); }
      if self.commands_receiver.is_closed() {
        return;
      }
      self.clock_recv.update();
      if let Some(clkovl) = self.clock_recv.get() {
        let had_clock = self.clock.is_ready(); // TODO simplify
        self.clock.update_overlay(*clkovl);
        if !had_clock {
          let now = self.now().unwrap();
          for flow in &mut self.flows.iter_mut().filter_map(|opt| opt.as_mut()) {
            flow.bootstrap_next_ts(now);
            flow.keep_alive(Instant::now());
          }
        }
      }
      let now_opt = self.now();
      if let Some(now) = now_opt {
        break now;
      } else {
        error!("clock unavailable, can't transmit. is the PTP daemon running? (@init)");
        for flow in self.flows.iter_mut().flatten() {
          flow.poll_keepalives(Instant::now());
        }
        let command = tokio::select! {
          command = self.commands_receiver.recv() => command.unwrap_or(Command::Shutdown),
          _ = tokio::time::sleep(Duration::from_millis(33)) => Command::NoOp,
        };
        if !self.handle_command(command) {
          return;
        }
      }
    };
    let mut next_on_transfer = now as Clock;
    let mut next_process_events = now as Clock;
    drop(now);

    set_current_thread_realtime(81);
    #[cfg(windows)]
    let _audio_scheduling = match crate::util::os::AudioSchedulingGuard::enter() {
      Ok(guard) => { info!("TX multimedia scheduling active (Pro Audio)"); Some(guard) },
      Err(error) => { warn!("TX multimedia scheduling unavailable; using fallback: {error}"); None },
    };
    let mut next_keepalive_poll = Instant::now();
    let mut next_diagnostic_report = Instant::now() + Duration::from_secs(1);
    let mut reported_clock_missing = false;
    loop {
      if self.commands_receiver.is_closed() {
        return;
      }
      if let Some(source) = self.packet_source.as_mut() { source.poll(); }
      let local_now = Instant::now();
      if local_now >= next_keepalive_poll {
        for flow in self.flows.iter_mut().flatten() {
          self.diagnostics.keepalives += flow.poll_keepalives(local_now);
        }
        next_keepalive_poll = local_now + PROCESS_EVENTS_INTERVAL;
      }
      if local_now >= next_diagnostic_report {
        info!("tx_diagnostics clock_valid={} active_flows={} packets_accepted={} send_errors={} keepalives_received={} largest_send_gap_us={}",
          self.clock.is_ready(), self.flows.iter().flatten().filter(|f|!f.expired.load(Ordering::Relaxed)).count(),
          self.diagnostics.packets, self.diagnostics.send_errors, self.diagnostics.keepalives, self.diagnostics.max_gap.as_micros());
        self.diagnostics.max_gap = Duration::ZERO;
        next_diagnostic_report = local_now + Duration::from_secs(1);
      }
      let min_next_ts = self
        .flows
        .iter()
        .filter_map(|opt| opt.as_ref())
        .filter(|flow| !flow.expired.load(Ordering::Relaxed) && !flow.channel_indices.is_empty())
        .map(|&ref flow| flow.next_ts as Clock)
        .min_by(|&a, &b| wrapped_diff(a, b).cmp(&0));

      let sleep_until =
        [min_next_ts, if self.on_transfer.is_some() { Some(next_on_transfer) } else { None }]
          .into_iter()
          .filter_map(|opt| opt)
          .min_by(|&a, &b| wrapped_diff(a as Clock, b as Clock).cmp(&0));

      if self.clock_recv.update() {
        if let Some(ovl) = self.clock_recv.get() {
          let was_ready = self.clock.is_ready();
          self.clock.update_overlay(*ovl);
          if !was_ready {
            if let Some(now) = self.now() {
              for flow in self.flows.iter_mut().flatten() {
                flow.bootstrap_next_ts(now);
              }
            }
          }
        } else {
          self.clock.clear_overlay();
        }
      }
      let now = if let Some(now) = self.now() {
        reported_clock_missing = false;
        now
      } else {
        if !reported_clock_missing {
          error!("clock unavailable; pausing audio while servicing control/keepalives");
          reported_clock_missing = true;
        }
        let command = tokio::select! {
          command = self.commands_receiver.recv() => command.unwrap_or(Command::Shutdown),
          _ = tokio::time::sleep(Duration::from_millis(10)) => Command::NoOp,
        };
        if !self.handle_command(command) {
          break;
        }
        continue;
      };

      let sleep_duration = sleep_until
        .and_then(|ts| self.clock.system_clock_duration_from_until(now as Clock, ts, sample_rate as u64))
        .unwrap_or(if self.packet_source.is_some() { Duration::from_millis(2) } else { Duration::from_secs(20) })
        .max(MIN_SLEEP);

      let command = if sleep_duration < SELECT_THRESHOLD {
        // on_transfer callback must be called to notify about transmission in previous iteration,
        // after updating current timestamp, before waiting
        let cur_ts_opt =
          min_next_ts.map(|n| n as usize).map(|n| if n == usize::MAX { usize::MAX - 1 } else { n });
        self
          .current_timestamp
          .store(cur_ts_opt.unwrap_or(usize::MAX), Ordering::SeqCst /*TODO: really needed?*/);
        self.on_transfer.as_ref().map(|transfer| (transfer.callback)());

        if !sleep_duration.is_zero() {
          std::thread::sleep(sleep_duration);
        }
        if let Some(now) = self.now() {
          let process_events = wrapped_diff(now as Clock, next_process_events) >= 0;
          self.transmit(&mut dither_rng, now, process_events);
          if process_events {
            next_process_events = (now as Clock).wrapping_add(process_events_interval);
            self.commands_receiver.try_recv().unwrap_or(Command::NoOp)
          } else {
            Command::NoOp
          }
        } else {
          error!("clock unavailable, can't transmit. is the PTP daemon running? (@non-select)");
          self.commands_receiver.try_recv().unwrap_or(Command::NoOp)
        }
      } else {
        // on_transfer callback must be called to notify about transmission in previous iteration,
        // after updating current timestamp, before waiting
        self.current_timestamp.store(usize::MAX, Ordering::SeqCst);
        self.on_transfer.as_ref().map(|transfer| (transfer.callback)());

        select! {
          recv_opt = self.commands_receiver.recv() => {
            recv_opt.unwrap_or(Command::Shutdown)
          },
          _ = tokio::time::sleep(sleep_duration) => {
            if let Some(now) = self.now() {
              self.transmit(&mut dither_rng, now, true);
            } else {
              error!("clock unavailable, can't transmit. is the PTP daemon running? (@select)");
            }
            Command::NoOp
          }
        }
      };

      let now_opt = if self.on_transfer.is_some() { self.now() } else { None };
      if let Some(transfer) = self.on_transfer.as_ref() {
        if let Some(now) = now_opt {
          if wrapped_diff(next_on_transfer, now as Clock) <= 0 {
            // TODO: /2 is a HACK
            next_on_transfer = next_on_transfer.wrapping_add(transfer.max_interval_samples / 2);
            let diff = wrapped_diff(next_on_transfer, now as Clock);
            if diff < 0 || diff > (transfer.max_interval_samples * 2).try_into().unwrap() {
              warn!("clock jumped, sanitizing next_on_transfer");
              next_on_transfer = (now as Clock).wrapping_add(transfer.max_interval_samples);
            }
          } else {
            next_on_transfer = (now as Clock).wrapping_add(transfer.max_interval_samples);
          }
        } else {
          error!(
            "clock unavailable, can't set next transfer notification time. is the PTP daemon running?"
          );
        }
      }

      if !self.handle_command(command) {
        break;
      }
    }
  }
  fn handle_command(&mut self, command: Command) -> bool {
    match command {
      Command::Shutdown => {
        return false;
      }
      Command::AddFlow {
        index,
        socket,
        channel_indices,
        fpp,
        bytes_per_sample,
        needs_keepalives,
        expired,
      } => {
        if let Some(source) = self.packet_source.as_mut() { source.remove(index); }
        let mut flow = Flow {
          socket,
          channel_indices,
          next_ts: 0,
          fpp,
          bytes_per_sample,
          expires: if needs_keepalives { Some(Instant::now()) } else { None },
          expired,
        };
        if let Some(now) = self.now() {
          flow.bootstrap_next_ts(now);
        }
        if needs_keepalives {
          flow.keep_alive(Instant::now());
        }
        let previous = std::mem::replace(&mut self.flows[index], Some(flow));
        debug_assert!(previous.is_none());
      }
      Command::RemoveFlow { index } => {
        if let Some(source) = self.packet_source.as_mut() { source.remove(index); }
        self.flows[index] = None; // TODO is freeing memory in realtime thread safe???
      }
      Command::SetChannels { index, channel_indices } => {
        let was_empty = self.flows[index]
          .as_ref()
          .is_some_and(|f| f.channel_indices.is_empty());
        let should_remove = channel_indices.is_empty()
          || self.flows[index]
            .as_ref()
            .is_some_and(|f| f.expired.load(Ordering::Relaxed));
        if should_remove {
          if let Some(source) = self.packet_source.as_mut() { source.remove(index); }
        }
        let now_opt = self.now();
        let flow = self.flows[index].as_mut().unwrap();
        flow.channel_indices = channel_indices;
        flow.keep_alive(Instant::now());
        if flow.expired.load(Ordering::Relaxed) {
          info!("resuscitating expired flow index={index}");
          if let Some(now) = now_opt {
            flow.bootstrap_next_ts(now);
          }
          flow.expired.store(false, Ordering::Release);
        } else if was_empty && !flow.channel_indices.is_empty() {
          if let Some(now) = now_opt {
            flow.bootstrap_next_ts(now);
          }
        }
      }
      Command::NoOp => {}
    }
    true
  }
}

struct FlowData {
  cookie: u16,
  remote: SocketAddr,
  expired: Arc<AtomicBool>,
  fpp: usize,
  bytes_per_sample: usize,
}

#[derive(Debug)]
pub struct FlowInfo {
  pub rx_hostname: Option<String>,
  pub rx_flow_name: Option<String>,
  pub dst_addr: Ipv4Addr,
  pub dst_port: u16,
  pub local_channel_indices: Vec<Option<usize>>,
}

impl FlowInfo {
  fn is_multicast(&self) -> bool {
    self.rx_hostname.is_none() && self.rx_flow_name.is_none()
  }
}

pub struct FlowsTransmitter {
  native_packets: bool,
  self_info: Arc<DeviceInfo>,
  flow_seq_id: AtomicU32,
  flows: BTreeMap<u32, FlowData>,
  ip_port_to_id: BTreeMap<SocketAddr, u32>,
  commands_sender: mpsc::Sender<Command>,
  flows_info: Vec<Option<FlowInfo>>,
}

fn split_handle(h: FlowHandle) -> (u32, u16) {
  (u32::from_be_bytes(h[0..4].try_into().unwrap()), u16::from_be_bytes(h[4..6].try_into().unwrap()))
}

#[cfg(test)]
mod keepalive_tests {
  use super::*;
  fn flow() -> (Flow, UdpSocket, Instant) {
    let socket = UdpSocket::bind("127.0.0.1:0").unwrap();
    let peer = UdpSocket::bind("127.0.0.1:0").unwrap();
    socket.connect(peer.local_addr().unwrap()).unwrap();
    peer.connect(socket.local_addr().unwrap()).unwrap();
    socket.set_nonblocking(true).unwrap();
    let now = Instant::now();
    (
      Flow {
        socket,
        channel_indices: vec![Some(0)],
        next_ts: 0,
        fpp: 60,
        bytes_per_sample: 3,
        expires: Some(now + Duration::from_secs(4)),
        expired: Arc::new(AtomicBool::new(false)),
      },
      peer,
      now,
    )
  }
  #[test]
  fn keepalive_renews_on_local_time_without_a_media_clock() {
    let (mut flow, peer, now) = flow();
    peer.send(b"KEEPALIVE").unwrap();
    let deadline = Instant::now() + Duration::from_secs(1);
    let mut buffer = [0u8; 16];
    while flow.socket.peek(&mut buffer).is_err() {
      assert!(Instant::now() < deadline, "loopback keepalive did not arrive");
      std::thread::sleep(Duration::from_millis(1));
    }
    let later = now + Duration::from_secs(3);
    flow.poll_keepalives(later);
    assert_eq!(flow.expires, Some(later + Duration::from_secs(4)));
    assert!(!flow.expired.load(Ordering::Relaxed));
    flow.poll_keepalives(now + Duration::from_secs(6));
    assert!(!flow.expired.load(Ordering::Relaxed));
  }
  #[test]
  fn missing_keepalives_expire_without_requiring_media_clock_progress() {
    let (mut flow, _peer, now) = flow();
    flow.poll_keepalives(now + Duration::from_secs(5));
    assert!(flow.expired.load(Ordering::Relaxed));
  }
}

impl FlowsTransmitter {
  async fn run<P: ProxyToSamplesBuffer>(
    rx: mpsc::Receiver<Command>,
    tx_source_bit_depth: u8,
    clock_recv: RealTimeBoxReceiver<Option<ClockOverlay>>,
    sample_rate: u32,
    latency_ns: usize,
    max_lag_samples: usize,
    channels_outputs: Vec<RBOutput<Sample, P>>,
    start_time_rx: Option<tokio::sync::oneshot::Receiver<Clock>>,
    current_timestamp: Arc<AtomicUsize>,
    on_transfer: Option<TransferNotifier>,
    packet_source: Option<Box<dyn super::PacketSource>>,
  ) {
    let latency: u32 = (latency_ns as u64 * sample_rate as u64 / 1_000_000_000u64).try_into().unwrap();
    let mut internal = FlowsTransmitterInternal {
      commands_receiver: rx,
      clock_recv,
      sample_rate,
      flows: (0..MAX_FLOWS).map(|_| None).collect_vec(),
      clock: MediaClock::new(false /* TODO */),
      channels_sources: channels_outputs,
      packet_source,
      send_latency_samples: latency.try_into().unwrap(), // TODO in ALSA plugin should be 0, the more the worse because aplay wants to fill the whole buffer
      max_lag_samples,
      timestamp_shift: (0 as ClockDiff).wrapping_sub_unsigned(latency.try_into().unwrap()),
      tx_source_bit_depth,
      current_timestamp,
      on_transfer,
      diagnostics: TxDiagnostics::default(),
    };
    internal.run(start_time_rx).await;
  }
  pub fn start<P: ProxyToSamplesBuffer + Send + Sync + 'static>(
    self_info: Arc<DeviceInfo>,
    tx_latency_ns: usize,
    tx_source_bit_depth: u8,
    clock_recv: RealTimeBoxReceiver<Option<ClockOverlay>>,
    channels_outputs: Vec<RBOutput<Sample, P>>,
    start_time_rx: Option<tokio::sync::oneshot::Receiver<Clock>>,
    current_timestamp: Arc<AtomicUsize>,
    on_transfer: Option<TransferNotifier>,
    packet_source: Option<Box<dyn super::PacketSource>>,
  ) -> (Self, JoinHandle<()>) {
    let native_packets = packet_source.is_some();
    let (tx, rx) = mpsc::channel(100);
    let tx1 = tx.clone();
    let srate = self_info.sample_rate;
    // TODO dehardcode latency_ns
    let thread_join = run_future_in_new_thread("flows TX", move || {
      Self::run(
        rx,
        tx_source_bit_depth,
        clock_recv,
        srate,
        0, /*LATENCY TODO*/
        // we set max_lag_samples to tx latency because it doesn't make sense to send samples older than that
        (tx_latency_ns as u64 * srate as u64 / 1_000_000_000u64).try_into().unwrap(),
        channels_outputs,
        start_time_rx,
        current_timestamp,
        on_transfer,
        packet_source,
      )
      .boxed_local()
    });
    return (
      Self {
        native_packets,
        commands_sender: tx,
        self_info: self_info.clone(),
        flow_seq_id: 0.into(),
        flows: BTreeMap::new(),
        ip_port_to_id: BTreeMap::new(),
        flows_info: (0..MAX_FLOWS).map(|_| None).collect_vec(),
      },
      thread_join,
    );
  }
  pub async fn shutdown(&self) {
    self.commands_sender.send(Command::Shutdown).await.log_and_forget();
  }

  pub fn destination_exists(&self, dst_addr: Ipv4Addr, dst_port: u16) -> bool {
    let socket_addr = SocketAddr::new(IpAddr::V4(dst_addr), dst_port);
    self.ip_port_to_id.contains_key(&socket_addr)
  }
  pub async fn add_flow(
    &mut self,
    flow_info: FlowInfo,
    fpp: usize,
    bytes_per_sample: usize,
    requested_flow_index: Option<u32>,
    is_multicast: bool,
  ) -> Result<(usize, FlowHandle), std::io::Error> {
    let channel_indices = flow_info.local_channel_indices.clone();
    if !(FPP_MIN as usize..=FPP_MAX as usize).contains(&fpp) || channel_indices.is_empty() ||
       channel_indices.len()>MAX_CHANNELS_IN_FLOW as usize || !(2..=4).contains(&bytes_per_sample) ||
       (self.native_packets && bytes_per_sample!=3) ||
       9 + fpp * channel_indices.len() * bytes_per_sample > MTU ||
       channel_indices.iter().flatten().any(|&i| i>=self.self_info.tx_channels.len()) {
      return Err(std::io::Error::new(std::io::ErrorKind::InvalidInput,"unsupported packet format or mapping"));
    }
    let dst_addr = SocketAddr::new(IpAddr::V4(flow_info.dst_addr), flow_info.dst_port);
    let (flow_index, cookie) = match self.ip_port_to_id.get(&dst_addr) {
      None => {
        self.scan_expired().await;
        let mut counter = 0;
        let flow_index = loop {
          let flow_index = requested_flow_index
            .unwrap_or_else(|| self.flow_seq_id.fetch_add(1, atomic::Ordering::AcqRel) % MAX_FLOWS);
          if !self.flows.contains_key(&flow_index) {
            if requested_flow_index.is_some() && self.flows_info[flow_index as usize].is_some() {
              error!("requested flow index which is reserved: {flow_index}");
              return Err(std::io::Error::from(std::io::ErrorKind::ResourceBusy));
            } else {
              break flow_index;
            }
          }
          if requested_flow_index.is_some() {
            error!("requested flow index which is already in use: {flow_index}");
            return Err(std::io::Error::from(std::io::ErrorKind::ResourceBusy));
          }
          counter += 1;
          if counter > MAX_FLOWS {
            error!("ran out of flows! {MAX_FLOWS}");
            return Err(std::io::Error::from(std::io::ErrorKind::OutOfMemory));
          }
        };
        let flow = FlowData {
          cookie: thread_rng().gen(),
          remote: dst_addr.clone(),
          // we're adding multicast flow as 'expired' to give it grace period for multicast address collission detection
          expired: Arc::new(AtomicBool::new(is_multicast)),
          fpp,
          bytes_per_sample,
        };

        let socket = UdpSocket::bind(SocketAddr::new(IpAddr::V4(self.self_info.ip_address), 0))?;
        socket.connect(dst_addr)?;
        socket.set_nonblocking(true)?;
        //socket.set_read_timeout(Some(Duration::from_micros(1)))?;

        self
          .commands_sender
          .send(Command::AddFlow {
            index: flow_index as usize,
            socket,
            channel_indices: channel_indices.clone(),
            fpp,
            bytes_per_sample,
            needs_keepalives: !is_multicast,
            expired: flow.expired.clone(),
          })
          .await
          .map_err(|_| std::io::Error::from(std::io::ErrorKind::BrokenPipe))?;

        let cookie = flow.cookie;
        self.flows.insert(flow_index, flow);
        (flow_index, cookie)
      }
      Some(&flow_index) => {
        warn!("got add flow request for already existing flow, setting channels instead");
        // TODO FIXME what if fpp or bytes_per_sample change?
        self
          .commands_sender
          .send(Command::SetChannels {
            index: flow_index as usize,
            channel_indices: channel_indices.clone(),
          })
          .await
          .unwrap();
        (flow_index, self.flows.get(&flow_index).unwrap().cookie)
      }
    };

    self.ip_port_to_id.insert(dst_addr, flow_index);

    let mut flow_handle = [0u8; 6];
    flow_handle[0..4].copy_from_slice(&flow_index.to_be_bytes());
    flow_handle[4..6].copy_from_slice(&cookie.to_be_bytes());

    self.flows_info[flow_index as usize] = Some(flow_info);

    Ok((flow_index as usize, flow_handle))
  }
  pub fn activate_multicast_flow(&mut self, flow_index: u32) {
    // this is called for multicast flows after grace period
    self.flows.get(&flow_index).as_ref().unwrap().expired.store(false, Ordering::Release);
  }
  pub fn random_multicast_destination(&self) -> (Ipv4Addr, u16) {
    loop {
      let port = MEDIA_PORT;
      let ip = Ipv4Addr::new(239, 255, thread_rng().gen(), thread_rng().gen());
      if !self.destination_exists(ip, port) {
        return (ip, port);
      }
    }
  }

  fn get_flow(&self, handle: FlowHandle) -> Option<(u32, &FlowData)> {
    let (id, cookie) = split_handle(handle);
    self.flows.get(&id).filter(|flow| flow.cookie == cookie).map(|flow| (id, flow))
  }
  async fn remove_flow_internal(&mut self, index: u32) {
    if let Some(flow) = self.flows.remove(&index) {
      self.ip_port_to_id.remove(&flow.remote);
    }
    self.flows_info[index as usize] = None;
    self.commands_sender.send(Command::RemoveFlow { index: index as usize }).await.unwrap();
  }
  pub async fn remove_flow(&mut self, handle: FlowHandle) -> Result<usize, std::io::Error> {
    if let Some((id, _)) = self.get_flow(handle) {
      self.remove_flow_internal(id).await;
      Ok(id as usize)
    } else {
      Err(std::io::Error::from(std::io::ErrorKind::NotFound))
    }
  }
  pub async fn remove_multicast_flow(&mut self, index: u32) -> Result<(), std::io::Error> {
    if let Some(Some(info)) = self.flows_info.get(index as usize).as_ref() {
      if info.rx_flow_name.is_none() && info.rx_hostname.is_none() {
        self.remove_flow_internal(index).await;
        Ok(())
      } else {
        error!("trying to remove non-multicast flow which can be only managed using a handle");
        Err(std::io::Error::from(std::io::ErrorKind::PermissionDenied))
      }
    } else {
      Err(std::io::Error::from(std::io::ErrorKind::NotFound))
    }
  }
  pub async fn set_channels(
    &mut self,
    handle: FlowHandle,
    channel_indices: impl IntoIterator<Item = Option<usize>>,
  ) -> Result<usize, std::io::Error> {
    if let Some((index, flow)) = self.get_flow(handle) {
      let channel_indices = channel_indices.into_iter().collect_vec();
      if channel_indices.len() > MAX_CHANNELS_IN_FLOW as usize
        || 9 + flow.fpp * channel_indices.len() * flow.bytes_per_sample > MTU
        || channel_indices
          .iter()
          .flatten()
          .any(|&i| i >= self.self_info.tx_channels.len())
      {
        return Err(std::io::Error::new(
          std::io::ErrorKind::InvalidInput,
          "unsupported packet format or mapping",
        ));
      }
      self
        .commands_sender
        .send(Command::SetChannels { index: index as usize, channel_indices: channel_indices.clone() })
        .await
        .map_err(|_| std::io::Error::from(std::io::ErrorKind::BrokenPipe))?;

      self.flows_info[index as usize].as_mut().unwrap().local_channel_indices = channel_indices;
      Ok(index as usize)
    } else {
      Err(std::io::Error::from(std::io::ErrorKind::NotFound))
    }
  }
  async fn scan_expired(&mut self) {
    let expired_ids: Vec<u32> = self
      .flows
      .iter()
      .filter_map(|(index, flow)| {
        if flow.expired.load(Ordering::Acquire)
          && !self.flows_info[*index as usize].as_ref().unwrap().is_multicast()
        {
          info!("removing expired flow (internal id {index}) dst {}", flow.remote);
          Some(*index)
        } else {
          None
        }
      })
      .collect_vec();
    for id in expired_ids {
      self.remove_flow_internal(id).await;
    }
  }
  pub fn is_empty(&self) -> bool {
    self.flows.is_empty()
  }
  pub fn get_flows_info(&self) -> &Vec<Option<FlowInfo>> {
    &self.flows_info
  }
}

/// Deterministic loopback harness pairing `FlowsTransmitter` and `FlowsTransmitterInternal`
/// over real loopback UDP sockets for integration testing without wall-clock PTP dependencies.
#[doc(hidden)]
pub struct LoopbackTransmitterHarness {
  transmitter: FlowsTransmitter,
  internal: FlowsTransmitterInternal<crate::ring_buffer::OwnedBuffer<super::AtomicSample>>,
  rng: SmallRng,
}

impl LoopbackTransmitterHarness {
  pub fn new(sample_rate: u32, channels: usize, packet_source: Box<dyn super::PacketSource>) -> Self {
    let mut settings_map = BTreeMap::new();
    settings_map.insert("SAMPLE_RATE".into(), sample_rate.to_string());
    let mut settings = super::settings::Settings::new(
      "NSP Loopback Test",
      "NSPLoop",
      Some(Ipv4Addr::LOCALHOST),
      &settings_map,
    );
    settings.make_tx_channels(channels);
    let self_info = Arc::new(settings.self_info);
    let (tx, rx) = mpsc::channel(64);
    let (_, clock_recv) = crate::util::real_time_box_channel::channel(Box::new(None));
    let transmitter = FlowsTransmitter {
      native_packets: true,
      commands_sender: tx,
      self_info,
      flow_seq_id: 0.into(),
      flows: BTreeMap::new(),
      ip_port_to_id: BTreeMap::new(),
      flows_info: (0..MAX_FLOWS).map(|_| None).collect_vec(),
    };
    let internal = FlowsTransmitterInternal {
      commands_receiver: rx,
      clock_recv,
      sample_rate,
      flows: (0..MAX_FLOWS).map(|_| None).collect_vec(),
      clock: MediaClock::new(false),
      channels_sources: vec![],
      packet_source: Some(packet_source),
      send_latency_samples: 0,
      max_lag_samples: 192,
      timestamp_shift: 0,
      tx_source_bit_depth: 32,
      current_timestamp: Arc::new(AtomicUsize::new(0)),
      on_transfer: None,
      diagnostics: TxDiagnostics::default(),
    };
    Self { transmitter, internal, rng: SmallRng::seed_from_u64(1) }
  }

  pub async fn add_unicast_flow(
    &mut self,
    dst_port: u16,
    channels: Vec<Option<usize>>,
    fpp: usize,
  ) -> Result<usize, std::io::Error> {
    let (index, _) = self
      .transmitter
      .add_flow(
        FlowInfo {
          rx_hostname: Some("rx-host".into()),
          rx_flow_name: Some("unicast".into()),
          dst_addr: Ipv4Addr::LOCALHOST,
          dst_port,
          local_channel_indices: channels,
        },
        fpp,
        3,
        None,
        false,
      )
      .await?;
    self.drain_commands();
    Ok(index)
  }

  pub async fn add_multicast_flow(
    &mut self,
    dst_port: u16,
    channels: Vec<Option<usize>>,
    fpp: usize,
  ) -> Result<usize, std::io::Error> {
    let (index, _) = self
      .transmitter
      .add_flow(
        FlowInfo {
          rx_hostname: None,
          rx_flow_name: None,
          dst_addr: Ipv4Addr::LOCALHOST,
          dst_port,
          local_channel_indices: channels,
        },
        fpp,
        3,
        None,
        true,
      )
      .await?;
    self.transmitter.activate_multicast_flow(index as u32);
    self.drain_commands();
    Ok(index)
  }

  pub fn drain_commands(&mut self) {
    while let Ok(command) = self.internal.commands_receiver.try_recv() {
      if !self.internal.handle_command(command) {
        break;
      }
    }
  }

  pub fn flow_handle(&self, flow_index: usize) -> Option<FlowHandle> {
    let flow = self.transmitter.flows.get(&(flow_index as u32))?;
    let mut handle = [0u8; 6];
    handle[0..4].copy_from_slice(&(flow_index as u32).to_be_bytes());
    handle[4..6].copy_from_slice(&flow.cookie.to_be_bytes());
    Some(handle)
  }

  pub async fn set_channels(
    &mut self,
    handle: FlowHandle,
    channels: Vec<Option<usize>>,
  ) -> Result<usize, std::io::Error> {
    let index = self.transmitter.set_channels(handle, channels).await?;
    self.drain_commands();
    Ok(index)
  }

  pub fn set_flow_bytes_per_sample(&mut self, flow_index: usize, bytes_per_sample: usize) {
    if let Some(flow) = self.internal.flows[flow_index].as_mut() {
      flow.bytes_per_sample = bytes_per_sample;
    }
  }

  pub fn set_flow_next_ts(&mut self, flow_index: usize, next_ts: u64) {
    if let Some(flow) = self.internal.flows[flow_index].as_mut() {
      flow.next_ts = next_ts;
    }
  }

  pub fn transmit(&mut self, now: u64) {
    self.internal.transmit(&mut self.rng, now, false);
  }

  pub fn poll_keepalives(&mut self, now: Instant) -> u64 {
    let mut total = 0;
    for flow in self.internal.flows.iter_mut().flatten() {
      total += flow.poll_keepalives(now);
    }
    total
  }

  pub async fn scan_expired(&mut self) {
    self.transmitter.scan_expired().await;
    self.drain_commands();
  }

  pub fn flow_expired(&self, flow_index: usize) -> Option<bool> {
    self.internal.flows[flow_index].as_ref().map(|f| f.expired.load(Ordering::Acquire))
  }

  pub fn has_flow(&self, flow_index: usize) -> bool {
    self.transmitter.flows.contains_key(&(flow_index as u32))
      && self.transmitter.flows_info[flow_index].is_some()
      && self.internal.flows[flow_index].is_some()
  }

  pub fn remove_all_flows(&mut self) {
    for index in 0..self.internal.flows.len() {
      if self.internal.flows[index].take().is_some() {
        if let Some(source) = self.internal.packet_source.as_mut() {
          source.remove(index);
        }
      }
    }
  }
}
