//! Integration test: malformed, truncated, and overflow-offset UDP packets to ARC and flows control
//! servers must never panic the server tasks and must leave valid protocol queries working.

#![cfg(unix)] // Uses the Unix usrvclock daemon; Windows has a native PTP provider.

use std::collections::BTreeMap;
use std::net::{Ipv4Addr, SocketAddrV4, UdpSocket};
use std::sync::atomic::{AtomicBool, AtomicUsize, Ordering};
use std::sync::{Arc, RwLock};
use std::time::Duration;

use inferno_aoip::device_server::{
  AtomicSample, DeviceServer, ExternalBufferParameters, Sample, Settings,
};

const SAMPLE_RATE: u32 = 48000;
const START_CODE: u16 = 0x27FF;

fn start_clock_server(path: &str, running: Arc<AtomicBool>) -> std::thread::JoinHandle<()> {
  let path = path.to_string();
  std::thread::spawn(move || {
    let mut server = usrvclock::Server::new(path.into()).unwrap();
    let overlay = usrvclock::ClockOverlay {
      clock_id: 1i64, // CLOCK_MONOTONIC
      last_sync: 0,
      shift: 0,
      freq_scale: 0.0,
    };
    while running.load(Ordering::Relaxed) {
      server.send(overlay);
      std::thread::sleep(Duration::from_millis(50));
    }
  })
}

fn build_req_resp_packet(seqnum: u16, opcode1: u16, opcode2: u16, content: &[u8]) -> Vec<u8> {
  let total_len = (10 + content.len()) as u16;
  let mut pkt = Vec::with_capacity(total_len as usize);
  pkt.extend_from_slice(&START_CODE.to_be_bytes());
  pkt.extend_from_slice(&total_len.to_be_bytes());
  pkt.extend_from_slice(&seqnum.to_be_bytes());
  pkt.extend_from_slice(&opcode1.to_be_bytes());
  pkt.extend_from_slice(&opcode2.to_be_bytes());
  pkt.extend_from_slice(content);
  pkt
}

fn find_free_port_block() -> u16 {
  // Bind four consecutive UDP ports on 127.0.0.1 to pick a clean ALT_PORT block.
  for base in (20000..60000).step_by(10) {
    let sockets: Vec<_> = (0..4)
      .filter_map(|offset| UdpSocket::bind(SocketAddrV4::new(Ipv4Addr::LOCALHOST, base + offset)).ok())
      .collect();
    if sockets.len() == 4 {
      return base;
    }
  }
  panic!("could not find 4 consecutive free UDP ports on loopback");
}

fn recv_reply(sock: &UdpSocket, expected_seqnum: u16) -> Vec<u8> {
  let mut buf = [0u8; 2048];
  let deadline = std::time::Instant::now() + Duration::from_secs(2);
  while std::time::Instant::now() < deadline {
    match sock.recv(&mut buf) {
      Ok(n) if n >= 10 => {
        let seq = u16::from_be_bytes([buf[4], buf[5]]);
        if seq == expected_seqnum {
          return buf[..n].to_vec();
        }
      }
      Ok(_) => {}
      Err(e)
        if e.kind() == std::io::ErrorKind::WouldBlock
          || e.kind() == std::io::ErrorKind::TimedOut =>
      {
        break;
      }
      Err(e) => panic!("unexpected recv error: {e}"),
    }
  }
  panic!("timed out waiting for reply to seqnum {expected_seqnum}");
}

#[tokio::test(flavor = "multi_thread", worker_threads = 2)]
async fn test_malformed_udp_packets_do_not_crash_arc_or_flows_control() {
  let clock_path = format!("/tmp/inferno-udp-bounds-clock-{}", std::process::id());
  let _ = std::fs::remove_file(&clock_path);

  let clock_running = Arc::new(AtomicBool::new(true));
  let clock_thread = start_clock_server(&clock_path, clock_running.clone());
  tokio::time::sleep(Duration::from_millis(200)).await;

  let alt_port = find_free_port_block();
  let mut config = BTreeMap::new();
  config.insert("NAME".to_string(), "udp_bounds_test".to_string());
  config.insert("PROCESS_ID".to_string(), "99".to_string());
  config.insert("ALT_PORT".to_string(), alt_port.to_string());
  config.insert("RX_CHANNELS".to_string(), "2".to_string());
  config.insert("TX_CHANNELS".to_string(), "2".to_string());
  config.insert("SAMPLE_RATE".to_string(), SAMPLE_RATE.to_string());
  config.insert("CLOCK_PATH".to_string(), clock_path.clone());
  config.insert("BIND_IP".to_string(), "127.0.0.1".to_string());

  let mut settings = Settings::new("udp_bounds_test", "udp_bounds", Some(Ipv4Addr::LOCALHOST), &config);
  settings.make_rx_channels(2);
  settings.make_tx_channels(2);

  let mut server = DeviceServer::start(settings).await;
  // Enable RX subscriber so 0x3010 and 0x3014 paths are active.
  server.receive_with_callback(Box::new(|_, _| {})).await;
  // Enable TX so flows_control_server (0x0100/0x0101/0x0102) and tx_multicasts (0x2201/0x2202) are active.
  let tx_buffers: Vec<Arc<Vec<AtomicSample>>> =
    (0..2).map(|_| Arc::new((0..1024).map(|_| AtomicSample::new(0)).collect())).collect();
  let tx_params: Vec<ExternalBufferParameters<Sample>> = tx_buffers
    .iter()
    .map(|buf| unsafe {
      ExternalBufferParameters::new(buf.as_ptr(), buf.len(), 1, Arc::new(RwLock::new(true)), None)
    })
    .collect();
  let (tx_start_tx, tx_start_rx) = tokio::sync::oneshot::channel::<usize>();
  let tx_current_ts = Arc::new(AtomicUsize::new(usize::MAX));
  server.transmit_from_external_buffer(tx_params, tx_start_rx, tx_current_ts, None).await;
  let _ = tx_start_tx.send(0);
  tokio::time::sleep(Duration::from_millis(200)).await;

  let arc_addr = SocketAddrV4::new(Ipv4Addr::LOCALHOST, alt_port);
  let flows_addr = SocketAddrV4::new(Ipv4Addr::LOCALHOST, alt_port + 2);

  let client = UdpSocket::bind(SocketAddrV4::new(Ipv4Addr::LOCALHOST, 0)).unwrap();
  client.set_read_timeout(Some(Duration::from_secs(2))).unwrap();

  // 1. Baseline ARC health probe: channels_and_flows_count (0x1000) -> 44-byte reply.
  client.send_to(&build_req_resp_packet(1, 0x1000, 0, &[]), arc_addr).unwrap();
  let reply = recv_reply(&client, 1);
  assert_eq!(reply.len(), 44, "expected 44-byte reply to 0x1000");

  // 2. Malformed ARC packets across 0x2013, 0x3001, 0x2201, 0x2202, 0x3010, 0x3014.
  let malformed_arc_packets = vec![
    // 0x2013 rename_tx_channels: 0-byte, 1-byte, 6-byte (exact struct size with count=1)
    build_req_resp_packet(10, 0x2013, 0, &[]),
    build_req_resp_packet(11, 0x2013, 0, &[0]),
    build_req_resp_packet(12, 0x2013, 0, &[0, 1, 0, 0, 0, 1]),
    // 0x3001 rename_rx_channels: 0-byte, 1-byte, 4-byte (exact struct size with count=1)
    build_req_resp_packet(13, 0x3001, 0, &[]),
    build_req_resp_packet(14, 0x3001, 0, &[0]),
    build_req_resp_packet(15, 0x3001, 0, &[0, 1, 0, 1]),
    // 0x2201 create_multicast_tx_flow: empty, descr_offset < HEADER_LENGTH (0), overflow offset (0xFFFF)
    build_req_resp_packet(16, 0x2201, 0, &[]),
    build_req_resp_packet(17, 0x2201, 0, &[0, 1, 0, 0]),
    build_req_resp_packet(18, 0x2201, 0, &[0, 1, 0xFF, 0xFF]),
    // 0x2202 delete_multicast_tx_flow: empty, 2-byte, 3-byte, 4-byte with inflated count
    build_req_resp_packet(19, 0x2202, 0, &[]),
    build_req_resp_packet(20, 0x2202, 0, &[0, 1]),
    build_req_resp_packet(21, 0x2202, 0, &[0, 1, 0]),
    build_req_resp_packet(22, 0x2202, 0, &[0xFF, 0xFF, 0, 0]),
    // 0x3010 set_channels_subscriptions: empty, 6-byte (exact struct size with count=1)
    build_req_resp_packet(23, 0x3010, 0, &[]),
    build_req_resp_packet(24, 0x3010, 0, &[0, 1, 0, 1, 0, 0]),
    // 0x3014 netaudio unsubscribe: empty, 5-byte, channel_id=0, out-of-range channel_id
    build_req_resp_packet(25, 0x3014, 0, &[]),
    build_req_resp_packet(26, 0x3014, 0, &[0, 1, 0, 0, 0]),
    build_req_resp_packet(27, 0x3014, 0, &[0, 1, 0, 0, 0, 0]),
    build_req_resp_packet(28, 0x3014, 0, &[0, 1, 0, 0, 0xFF, 0xFF]),
  ];

  for pkt in &malformed_arc_packets {
    client.send_to(pkt, arc_addr).unwrap();
  }

  // Re-send valid 0x1000 health probe -> ARC server must still reply with 44 bytes.
  client.send_to(&build_req_resp_packet(100, 0x1000, 0, &[]), arc_addr).unwrap();
  let reply_after = recv_reply(&client, 100);
  assert_eq!(reply_after.len(), 44, "ARC server stopped responding after malformed packets");

  // 3. Malformed flows control packets across 0x0100 and 0x0102.
  let mut fc_0100_inflated = vec![0u8; 32];
  fc_0100_inflated[12..14].copy_from_slice(&u16::MAX.to_be_bytes());

  let malformed_fc_packets = vec![
    // 0x0100 request flow: empty, 16-byte, inflated num_channels
    build_req_resp_packet(200, 0x0100, 0, &[]),
    build_req_resp_packet(201, 0x0100, 0, &[0u8; 16]),
    build_req_resp_packet(202, 0x0100, 0, &fc_0100_inflated),
    // 0x0102 update flow: empty, 7-byte, inflated num_channels, truncated channel list
    build_req_resp_packet(203, 0x0102, 0, &[]),
    build_req_resp_packet(204, 0x0102, 0, &[1, 2, 3, 4, 5, 6, 0]),
    build_req_resp_packet(205, 0x0102, 0, &[1, 2, 3, 4, 5, 6, 0xFF, 0xFF]),
    build_req_resp_packet(206, 0x0102, 0, &[1, 2, 3, 4, 5, 6, 0, 4, 0, 1]),
  ];

  for pkt in &malformed_fc_packets {
    client.send_to(pkt, flows_addr).unwrap();
  }

  // Send a valid 0x0101 stop-flow for an unknown handle -> flows control server must still reply.
  client.send_to(&build_req_resp_packet(300, 0x0101, 0, &[1, 2, 3, 4, 5, 6]), flows_addr).unwrap();
  let fc_reply = recv_reply(&client, 300);
  assert_eq!(fc_reply.len(), 10, "flows control server stopped responding after malformed packets");

  server.shutdown().await;
  clock_running.store(false, Ordering::Relaxed);
  let _ = clock_thread.join();
  let _ = std::fs::remove_file(&clock_path);
}
