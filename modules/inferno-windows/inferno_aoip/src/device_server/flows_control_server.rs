use crate::common::*;
use crate::device_server::flows_tx::FlowInfo;
use itertools::Itertools;
use std::net::{IpAddr, Ipv4Addr, SocketAddr};
use std::sync::Arc;
use tokio::sync::Mutex;

use super::flows_tx::{FlowsTransmitter, FPP_MAX, MAX_FLOWS};
use crate::protocol::flows_control::{FlowControlError, FlowHandle};
use crate::{
  byte_utils::{make_u16, SliceReader},
  device_info::DeviceInfo,
  net_utils::UdpSocketWrapper,
  protocol::req_resp,
};
use tokio::sync::broadcast::Receiver as BroadcastReceiver;

#[derive(Debug, PartialEq, Eq)]
struct ParsedFlowRequest {
  hostname: String,
  rx_flow_name: String,
  sample_rate: u32,
  bits_per_sample: u32,
  channel_indices: Vec<Option<usize>>,
  fpp: u16,
  rx_ip: Ipv4Addr,
  rx_port: u16,
}

fn parse_request_flow_0x0100(content: &[u8], req_bytes: &[u8]) -> Option<ParsedFlowRequest> {
  let reader = SliceReader::new(content);
  if reader.len() < 16 {
    error!("invalid flow request, too short packet: {}", hex::encode(content));
    return None;
  }
  let hostname_offset = usize::from(reader.read_u16_be(0)?);
  let sample_rate = reader.read_u32_be(2)?;
  let bits_per_sample = reader.read_u32_be(6)?;
  let one = reader.read_u16_be(10)?;
  if one != 1 {
    warn!("expecting 1, received {one:#x}");
  }
  let num_channels = reader.read_u16_be(12)?;
  let remote_descr_offset = usize::from(reader.read_u16_be(14)?);

  let Some(channels_bytes_len) = usize::from(num_channels).checked_mul(2) else {
    error!("invalid flow request, channels count overflow: {num_channels}");
    return None;
  };
  let Some(channels_end) = 16usize.checked_add(channels_bytes_len) else {
    error!("invalid flow request, channels offset overflow: {num_channels}");
    return None;
  };
  let Some(tail_end) = channels_end.checked_add(10) else {
    error!("invalid flow request, tail offset overflow: {num_channels}");
    return None;
  };
  if reader.len() < tail_end {
    error!("invalid flow request, truncated channels or tail: {}", hex::encode(content));
    return None;
  }

  let channels_bytes = reader.slice(16, channels_bytes_len)?;
  let fpp = reader.read_u16_be(channels_end.checked_add(6)?)?;
  let rx_flow_name_offset = usize::from(reader.read_u16_be(channels_end.checked_add(8)?)?);

  let req_reader = SliceReader::new(req_bytes);
  let hostname = match req_reader.read_0term_str(hostname_offset) {
    Ok(s) => s.to_owned(),
    Err(e) => {
      error!("invalid flow request, failed to read hostname at offset {hostname_offset}: {e:?}");
      return None;
    }
  };
  let rx_flow_name = match req_reader.read_0term_str(rx_flow_name_offset) {
    Ok(s) => s.to_owned(),
    Err(e) => {
      error!("invalid flow request, failed to read rx_flow_name at offset {rx_flow_name_offset}: {e:?}");
      return None;
    }
  };

  let Some(remote_descr) = req_reader.slice(remote_descr_offset, 8) else {
    error!("packet too short for remote descriptor at offset {remote_descr_offset}: {}", hex::encode(req_bytes));
    return None;
  };
  let remote_reader = SliceReader::new(remote_descr);
  let magic_0 = remote_reader.read_u8(0)?;
  let magic_1 = remote_reader.read_u8(1)?;
  if magic_0 != 0x08 || magic_1 != 0x02 {
    warn!("expected 0x0802, got 0x{magic_0:02x}{magic_1:02x}");
  }
  let rx_port = remote_reader.read_u16_be(2)?;
  let ip_bytes = remote_reader.read_array::<4>(4)?;
  let rx_ip = Ipv4Addr::from(ip_bytes);

  let channel_indices = channels_bytes
    .chunks_exact(2)
    .map(|chunk| make_u16(chunk[0], chunk[1]))
    .map(|id| id.checked_sub(1).map(usize::from))
    .collect_vec();

  Some(ParsedFlowRequest {
    hostname,
    rx_flow_name,
    sample_rate,
    bits_per_sample,
    channel_indices,
    fpp,
    rx_ip,
    rx_port,
  })
}

#[derive(Debug, PartialEq, Eq)]
struct ParsedUpdateFlow {
  handle: FlowHandle,
  channel_indices: Vec<Option<usize>>,
}

fn parse_update_flow_0x0102(content: &[u8]) -> Option<ParsedUpdateFlow> {
  let reader = SliceReader::new(content);
  if reader.len() < 8 {
    error!("invalid update flow request, too short packet: {}", hex::encode(content));
    return None;
  }
  let handle: FlowHandle = reader.read_array::<6>(0)?;
  let num_channels = reader.read_u16_be(6)?;
  let Some(channels_bytes_len) = usize::from(num_channels).checked_mul(2) else {
    error!("invalid update flow request, channels count overflow: {num_channels}");
    return None;
  };
  let Some(channels_bytes) = reader.slice(8, channels_bytes_len) else {
    error!("invalid update flow request, truncated channels list: {}", hex::encode(content));
    return None;
  };
  let channel_indices = channels_bytes
    .chunks_exact(2)
    .map(|chunk| make_u16(chunk[0], chunk[1]))
    .map(|id| id.checked_sub(1).map(usize::from))
    .collect_vec();
  Some(ParsedUpdateFlow { handle, channel_indices })
}

fn add_flow_error_code(error: &std::io::Error) -> u16 {
  match error.kind() {
    std::io::ErrorKind::InvalidInput => 0x0302u16,
    _ => FlowControlError::TooManyTXFlows as u16,
  }
}

pub async fn run_server(
  self_info: Arc<DeviceInfo>,
  flows_tx: Arc<Mutex<Option<FlowsTransmitter>>>,
  configured_fpp: Option<u16>,
  shutdown: BroadcastReceiver<()>,
) {
  let server =
    UdpSocketWrapper::new(Some(self_info.ip_address), self_info.flows_control_port, shutdown).await;
  let mut conn = req_resp::Connection::new(server);
  let mut recv_buff = crate::net_utils::ReceiveBuffer::new();
  // Explicit interoperability experiment only: a receiver may reject packet
  // sizes different from its request. Normal operation always honors the peer.
  let test_fpp = configured_fpp;
  if let Some(fpp) = test_fpp {
    warn!("experimental TX packet-size override enabled: {fpp} frames; receiver acceptance is not guaranteed");
  }
  while conn.should_work() {
    let request = match conn.recv(&mut recv_buff).await {
      Some(v) => v,
      None => continue,
    };

    if request.opcode2().read() == 0 {
      match request.opcode1().read() {
        0x0100 => {
          // request flow
          let req_bytes = request.into_storage();
          let c = req_bytes.get(req_resp::HEADER_LENGTH..).unwrap_or(&[]);
          let Some(parsed) = parse_request_flow_0x0100(c, req_bytes) else {
            continue;
          };

          info!(
            "{} requesting flow {} of channel indices {:?} at {}Hz {}bit {} fpp to {}:{}",
            parsed.hostname,
            parsed.rx_flow_name,
            parsed.channel_indices,
            parsed.sample_rate,
            parsed.bits_per_sample,
            parsed.fpp,
            parsed.rx_ip,
            parsed.rx_port
          );
          if parsed.channel_indices.iter().flatten().any(|&chi| chi >= self_info.tx_channels.len()) {
            error!("too large channel number, returning error");
            conn.respond_with_code(0x0302u16 /* ??? TODO */, &[]).await;
            continue;
          }
          if parsed.sample_rate != self_info.sample_rate {
            error!("sample rate mismatch, returning error");
            conn.respond_with_code(FlowControlError::SampleRateMismatch as u16, &[]).await;
            continue;
          }
          if parsed.fpp > FPP_MAX {
            error!("too large fpp, returning error");
            conn.respond_with_code(0x0302u16 /* TODO */, &[]).await;
            continue;
          }
          let effective_fpp = test_fpp.unwrap_or(parsed.fpp);
          if effective_fpp != parsed.fpp {
            warn!("experimental TX fpp override peer={} requested={} actual={effective_fpp}; not a negotiated packet-size agreement", parsed.hostname, parsed.fpp);
          }
          let flow_info = FlowInfo {
            rx_hostname: parsed.hostname.into(),
            rx_flow_name: parsed.rx_flow_name.into(),
            dst_addr: parsed.rx_ip,
            dst_port: parsed.rx_port,
            local_channel_indices: parsed.channel_indices,
          };
          let result = {
            let mut flows_tx_guard = flows_tx.lock().await;
            let Some(tx) = flows_tx_guard.as_mut() else {
              error!("received flow request but flows transmitter is not active");
              conn.respond_with_code(FlowControlError::TooManyTXFlows as u16, &[]).await;
              continue;
            };
            tx.add_flow(flow_info, effective_fpp as usize, (parsed.bits_per_sample / 8) as usize, None, false)
              .await
          };
          match result {
            Ok((_flow_index, handle)) => {
              conn.respond(&handle).await;
            }
            Err(e) => {
              let code = add_flow_error_code(&e);
              error!("adding flow failed (code={code:#06x}): {e:?}");
              conn.respond_with_code(code, &[]).await;
            }
          }
        }
        0x0101 => {
          // stop flow
          let handle: FlowHandle = if let Ok(handle) = request.content().try_into() {
            handle
          } else {
            error!("packet too short: {}", hex::encode(request.content()));
            continue;
          };
          let remove_res = {
            let mut flows_tx_guard = flows_tx.lock().await;
            let Some(tx) = flows_tx_guard.as_mut() else {
              error!("received stop flow request but flows transmitter is not active");
              conn.respond_with_code(FlowControlError::FlowNotFound as u16, &[]).await;
              continue;
            };
            tx.remove_flow(handle).await
          };
          if remove_res.is_ok() {
            info!("stopped flow {handle:?}");
            conn.respond(&[]).await;
          } else {
            warn!("received stop flow request for unknown handle {handle:?}");
            conn.respond_with_code(FlowControlError::FlowNotFound as u16, &[]).await;
          }
        }
        0x0102 => {
          // update flow
          let c = request.content();
          let Some(parsed) = parse_update_flow_0x0102(c) else {
            continue;
          };
          if parsed.channel_indices.iter().flatten().any(|&chi| chi >= self_info.tx_channels.len()) {
            error!("too large channel number in update flow, returning error");
            conn.respond_with_code(0x0302u16 /* ??? TODO */, &[]).await;
            continue;
          }
          let set_res = {
            let mut flows_tx_guard = flows_tx.lock().await;
            let Some(tx) = flows_tx_guard.as_mut() else {
              error!("received update flow request but flows transmitter is not active");
              conn.respond_with_code(FlowControlError::FlowNotFound as u16, &[]).await;
              continue;
            };
            tx.set_channels(parsed.handle, parsed.channel_indices.clone()).await
          };
          match set_res {
            Ok(_) => {
              info!("set channels {:?} in flow {:?}", parsed.channel_indices, parsed.handle);
              conn.respond(&[]).await;
            }
            Err(e) if e.kind() == std::io::ErrorKind::InvalidInput => {
              error!("invalid channel mapping in update flow {:?}: {e}", parsed.handle);
              conn.respond_with_code(0x0302u16 /* ??? TODO */, &[]).await;
            }
            Err(_) => {
              warn!("received update flow request for unknown handle {:?}", parsed.handle);
              conn.respond_with_code(FlowControlError::FlowNotFound as u16, &[]).await;
            }
          }
        }

        x => {
          error!("received unknown opcode1 {x:#04x}, content {}", hex::encode(request.content()));
          error!("whole packet: {:?}", hex::encode(request.into_storage()));
        }
      }
    } else {
      error!(
        "received unknown opcode2 {:#04x}, content {}",
        request.opcode2().read(),
        hex::encode(request.content())
      );
      error!("whole packet: {:?}", hex::encode(request.into_storage()));
    }
  }
  if let Some(tx) = flows_tx.lock().await.as_mut() {
    tx.shutdown().await;
  }
}

#[cfg(test)]
mod tests {
  use super::*;
  use crate::protocol::req_resp::HEADER_LENGTH;

  fn build_valid_0x0100_packet() -> Vec<u8> {
    // 10-byte req_resp header + 16-byte fixed content + 4-byte channels (2 channels) + 10-byte tail
    // + 8-byte remote descr + hostname + rx_flow_name
    let mut pkt = vec![0u8; HEADER_LENGTH];
    let content_start = pkt.len();
    let channels_count: u16 = 2;
    let tail_end_rel = 16 + (channels_count as usize) * 2 + 10;
    let remote_descr_offset = (content_start + tail_end_rel) as u16;
    let hostname_offset = remote_descr_offset + 8;
    let hostname = b"peer-host\0";
    let rx_flow_name_offset = hostname_offset + hostname.len() as u16;
    let rx_flow_name = b"1_2\0";

    // Fixed 16-byte header
    pkt.extend_from_slice(&hostname_offset.to_be_bytes());
    pkt.extend_from_slice(&48000u32.to_be_bytes());
    pkt.extend_from_slice(&24u32.to_be_bytes());
    pkt.extend_from_slice(&1u16.to_be_bytes());
    pkt.extend_from_slice(&channels_count.to_be_bytes());
    pkt.extend_from_slice(&remote_descr_offset.to_be_bytes());
    // 2 channels: id=1 (Some(0)), id=0 (None)
    pkt.extend_from_slice(&1u16.to_be_bytes());
    pkt.extend_from_slice(&0u16.to_be_bytes());
    // 10-byte tail: 6 unknown bytes + fpp (32) + rx_flow_name_offset
    pkt.extend_from_slice(&[0u8; 6]);
    pkt.extend_from_slice(&32u16.to_be_bytes());
    pkt.extend_from_slice(&rx_flow_name_offset.to_be_bytes());
    // Remote descriptor (8 bytes): 0x08 0x02, port 5004, ip 127.0.0.1
    pkt.extend_from_slice(&[0x08, 0x02]);
    pkt.extend_from_slice(&5004u16.to_be_bytes());
    pkt.extend_from_slice(&[127, 0, 0, 1]);
    // Strings
    pkt.extend_from_slice(hostname);
    pkt.extend_from_slice(rx_flow_name);
    pkt
  }

  #[test]
  fn parse_0x0100_valid_roundtrip() {
    let pkt = build_valid_0x0100_packet();
    let parsed = parse_request_flow_0x0100(&pkt[HEADER_LENGTH..], &pkt).unwrap();
    assert_eq!(parsed.hostname, "peer-host");
    assert_eq!(parsed.rx_flow_name, "1_2");
    assert_eq!(parsed.sample_rate, 48000);
    assert_eq!(parsed.bits_per_sample, 24);
    assert_eq!(parsed.channel_indices, vec![Some(0), None]);
    assert_eq!(parsed.fpp, 32);
    assert_eq!(parsed.rx_ip, Ipv4Addr::new(127, 0, 0, 1));
    assert_eq!(parsed.rx_port, 5004);
  }

  #[test]
  fn parse_0x0100_rejects_truncated_and_malformed() {
    // Empty & short content (< 16 bytes)
    assert_eq!(parse_request_flow_0x0100(&[], &[]), None);
    assert_eq!(parse_request_flow_0x0100(&[0u8; 15], &[0u8; 25]), None);
    // Exactly 16 bytes (missing 10-byte tail)
    assert_eq!(parse_request_flow_0x0100(&[0u8; 16], &[0u8; 26]), None);

    // Inflated num_channels (u16::MAX)
    let mut inflated = build_valid_0x0100_packet();
    inflated[HEADER_LENGTH + 12..HEADER_LENGTH + 14].copy_from_slice(&u16::MAX.to_be_bytes());
    assert_eq!(parse_request_flow_0x0100(&inflated[HEADER_LENGTH..], &inflated), None);

    // Out-of-bounds hostname_offset
    let mut bad_host = build_valid_0x0100_packet();
    bad_host[HEADER_LENGTH..HEADER_LENGTH + 2].copy_from_slice(&u16::MAX.to_be_bytes());
    assert_eq!(parse_request_flow_0x0100(&bad_host[HEADER_LENGTH..], &bad_host), None);

    // Invalid UTF-8 in hostname
    let mut bad_utf8 = build_valid_0x0100_packet();
    let host_off = u16::from_be_bytes([bad_utf8[HEADER_LENGTH], bad_utf8[HEADER_LENGTH + 1]]) as usize;
    bad_utf8[host_off] = 0xFF;
    bad_utf8[host_off + 1] = 0xFE;
    assert_eq!(parse_request_flow_0x0100(&bad_utf8[HEADER_LENGTH..], &bad_utf8), None);

    // Out-of-bounds rx_flow_name_offset
    let mut bad_flow_name = build_valid_0x0100_packet();
    let rx_off_pos = HEADER_LENGTH + 16 + 4 + 8;
    bad_flow_name[rx_off_pos..rx_off_pos + 2].copy_from_slice(&u16::MAX.to_be_bytes());
    assert_eq!(parse_request_flow_0x0100(&bad_flow_name[HEADER_LENGTH..], &bad_flow_name), None);

    // Out-of-bounds remote_descr_offset
    let mut bad_remote = build_valid_0x0100_packet();
    bad_remote[HEADER_LENGTH + 14..HEADER_LENGTH + 16].copy_from_slice(&u16::MAX.to_be_bytes());
    assert_eq!(parse_request_flow_0x0100(&bad_remote[HEADER_LENGTH..], &bad_remote), None);

    // remote_descr_offset pointing only 4 bytes before end (needs 8)
    let mut short_remote = build_valid_0x0100_packet();
    let near_end = (short_remote.len() - 4) as u16;
    short_remote[HEADER_LENGTH + 14..HEADER_LENGTH + 16].copy_from_slice(&near_end.to_be_bytes());
    assert_eq!(parse_request_flow_0x0100(&short_remote[HEADER_LENGTH..], &short_remote), None);
  }

  #[test]
  fn parse_0x0102_valid_and_bounds() {
    // Truncated (< 8 bytes)
    assert_eq!(parse_update_flow_0x0102(&[]), None);
    assert_eq!(parse_update_flow_0x0102(&[1, 2, 3, 4, 5, 6, 0]), None);

    // 0 channels (exact 8 bytes) is valid
    let zero = parse_update_flow_0x0102(&[1, 2, 3, 4, 5, 6, 0, 0]).unwrap();
    assert_eq!(zero.handle, [1, 2, 3, 4, 5, 6]);
    assert!(zero.channel_indices.is_empty());

    // Inflated num_channels (u16::MAX) rejected before allocation
    assert_eq!(parse_update_flow_0x0102(&[1, 2, 3, 4, 5, 6, 0xFF, 0xFF]), None);

    // Truncated channel list (declares 2 channels = 4 bytes, only 2 bytes present)
    assert_eq!(parse_update_flow_0x0102(&[1, 2, 3, 4, 5, 6, 0, 2, 0, 1]), None);

    // Valid 2 channels: id=2 (Some(1)), id=0 (None)
    let valid = parse_update_flow_0x0102(&[1, 2, 3, 4, 5, 6, 0, 2, 0, 2, 0, 0]).unwrap();
    assert_eq!(valid.handle, [1, 2, 3, 4, 5, 6]);
    assert_eq!(valid.channel_indices, vec![Some(1), None]);
  }

  #[test]
  fn add_flow_maps_invalid_input_to_0x0302_and_other_errors_to_too_many_tx_flows() {
    let invalid = std::io::Error::new(std::io::ErrorKind::InvalidInput, "unsupported packet format");
    assert_eq!(add_flow_error_code(&invalid), 0x0302u16);

    let oom = std::io::Error::from(std::io::ErrorKind::OutOfMemory);
    assert_eq!(add_flow_error_code(&oom), FlowControlError::TooManyTXFlows as u16);

    let broken = std::io::Error::from(std::io::ErrorKind::BrokenPipe);
    assert_eq!(add_flow_error_code(&broken), FlowControlError::TooManyTXFlows as u16);
  }
}
