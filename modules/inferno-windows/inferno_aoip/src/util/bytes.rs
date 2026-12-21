use std::cmp::min;
use std::error::Error;
use std::io;
use std::str;

use bytebuffer::ByteBuffer;

pub fn H(u: u16) -> u8 {
  return (u >> 8) as u8;
}
pub fn L(u: u16) -> u8 {
  return u as u8;
}

pub fn make_u16(h: u8, l: u8) -> u16 {
  return ((h as u16) << 8) | (l as u16);
}

pub fn write_str_to_buffer(buffer: &mut [u8], offset: usize, max_len: usize, s: &str) {
  let len = min(max_len, s.len());
  buffer[offset..offset + len].clone_from_slice(&s.as_bytes()[0..len]);
}

pub fn write_0term_str_to_bytebuffer(bytes: &mut ByteBuffer, s: &str) -> u16 {
  let offset = bytes.get_wpos();
  bytes.write_bytes(s.as_bytes());
  bytes.write_u8(0);
  return offset.try_into().unwrap();
}

pub fn write_0term_str_or_0_to_bytebuffer(bytes: &mut ByteBuffer, s: Option<&str>) -> u16 {
  if let Some(s) = s {
    write_0term_str_to_bytebuffer(bytes, s)
  } else {
    0
  }
}

pub fn align_wpos(bytes: &mut ByteBuffer, alignment: usize) {
  while (bytes.get_wpos() % alignment) != 0 {
    bytes.write_u8(0);
  }
}

pub fn read_0term_str_from_buffer(buffer: &[u8], offset: usize) -> Result<&str, Box<dyn Error>> {
  let tail = buffer.get(offset..).ok_or_else(|| Box::new(io::Error::from(io::ErrorKind::UnexpectedEof)) as Box<dyn Error>)?;
  if tail.is_empty() {
    return Err(Box::new(io::Error::from(io::ErrorKind::UnexpectedEof)));
  }
  let ntpos = tail.iter().position(|c| *c == 0).unwrap_or(tail.len());
  let str_bytes = tail.get(..ntpos).ok_or_else(|| Box::new(io::Error::from(io::ErrorKind::UnexpectedEof)) as Box<dyn Error>)?;
  str::from_utf8(str_bytes).map_err(|e| Box::new(e) as Box<dyn Error>)
}

/// Bounds-checked reader over an untrusted byte slice.
///
/// All slicing and offset arithmetic uses `.get()`, `checked_add()`,
/// `checked_sub()`, and `checked_mul()` so malformed packets never panic.
#[derive(Copy, Clone, Debug)]
pub struct SliceReader<'a> {
  bytes: &'a [u8],
}

impl<'a> SliceReader<'a> {
  pub fn new(bytes: &'a [u8]) -> Self {
    Self { bytes }
  }

  pub fn len(&self) -> usize {
    self.bytes.len()
  }

  pub fn is_empty(&self) -> bool {
    self.bytes.is_empty()
  }

  pub fn as_bytes(&self) -> &'a [u8] {
    self.bytes
  }

  pub fn slice(&self, start: usize, len: usize) -> Option<&'a [u8]> {
    let end = start.checked_add(len)?;
    self.bytes.get(start..end)
  }

  pub fn slice_from(&self, start: usize) -> Option<&'a [u8]> {
    self.bytes.get(start..)
  }

  pub fn slice_after_offset(&self, packet_offset: usize, base_offset: usize, len: usize) -> Option<&'a [u8]> {
    let start = packet_offset.checked_sub(base_offset)?;
    self.slice(start, len)
  }

  pub fn slice_from_offset(&self, packet_offset: usize, base_offset: usize) -> Option<&'a [u8]> {
    let start = packet_offset.checked_sub(base_offset)?;
    self.slice_from(start)
  }

  pub fn read_u8(&self, offset: usize) -> Option<u8> {
    self.bytes.get(offset).copied()
  }

  pub fn read_u16_be(&self, offset: usize) -> Option<u16> {
    let bytes = self.slice(offset, 2)?;
    Some(u16::from_be_bytes([bytes[0], bytes[1]]))
  }

  pub fn read_u32_be(&self, offset: usize) -> Option<u32> {
    let bytes = self.slice(offset, 4)?;
    Some(u32::from_be_bytes([bytes[0], bytes[1], bytes[2], bytes[3]]))
  }

  pub fn read_array<const N: usize>(&self, offset: usize) -> Option<[u8; N]> {
    self.slice(offset, N)?.try_into().ok()
  }

  pub fn read_0term_str(&self, offset: usize) -> Result<&'a str, Box<dyn Error>> {
    read_0term_str_from_buffer(self.bytes, offset)
  }
}

#[cfg(test)]
mod tests {
  use super::*;

  #[test]
  fn test_h_l_make_u16_roundtrip() {
    for &v in &[0u16, 0xFFFF, 0x1234] {
      assert_eq!(make_u16(H(v), L(v)), v);
    }
  }

  #[test]
  fn test_write_str_to_buffer_exact_fit() {
    let mut buf = [0u8; 5];
    write_str_to_buffer(&mut buf, 0, 5, "hello");
    assert_eq!(&buf, b"hello");
  }

  #[test]
  fn test_write_str_to_buffer_truncation() {
    let mut buf = [0u8; 3];
    write_str_to_buffer(&mut buf, 0, 3, "hello");
    assert_eq!(&buf, b"hel");
  }

  #[test]
  fn test_write_str_to_buffer_empty_string() {
    let mut buf = [0u8; 3];
    write_str_to_buffer(&mut buf, 0, 3, "");
    assert_eq!(&buf, &[0u8; 3]);
  }

  #[test]
  fn test_write_str_to_buffer_offset() {
    let mut buf = [0u8; 5];
    write_str_to_buffer(&mut buf, 2, 3, "abc");
    assert_eq!(&buf, &[0, 0, b'a', b'b', b'c']);
  }

  #[test]
  fn test_write_0term_str_to_bytebuffer_offset_and_trailing_zero() {
    let mut bytes = ByteBuffer::new();
    let offset = write_0term_str_to_bytebuffer(&mut bytes, "hi");
    assert_eq!(offset, 0);
    assert_eq!(bytes.into_vec(), vec![b'h', b'i', 0]);

    let mut bytes = ByteBuffer::new();
    bytes.write_u8(42);
    let offset = write_0term_str_to_bytebuffer(&mut bytes, "x");
    assert_eq!(offset, 1);
    assert_eq!(bytes.into_vec(), vec![42, b'x', 0]);
  }

  #[test]
  fn test_write_0term_str_or_0_to_bytebuffer_some_and_none() {
    let mut bytes = ByteBuffer::new();
    let offset = write_0term_str_or_0_to_bytebuffer(&mut bytes, Some("yo"));
    assert_eq!(offset, 0);
    assert_eq!(bytes.into_vec(), vec![b'y', b'o', 0]);

    let mut bytes = ByteBuffer::new();
    bytes.write_u8(1);
    let offset = write_0term_str_or_0_to_bytebuffer(&mut bytes, None);
    assert_eq!(offset, 0);
    assert_eq!(bytes.into_vec(), vec![1]);
  }

  #[test]
  fn test_align_wpos_various_alignments() {
    let mut bytes = ByteBuffer::new();
    bytes.write_u8(1);
    align_wpos(&mut bytes, 1);
    assert_eq!(bytes.get_wpos(), 1);
    assert_eq!(bytes.into_vec(), vec![1]);

    let mut bytes = ByteBuffer::new();
    bytes.write_u8(1);
    align_wpos(&mut bytes, 2);
    assert_eq!(bytes.get_wpos(), 2);
    assert_eq!(bytes.into_vec(), vec![1, 0]);

    let mut bytes = ByteBuffer::new();
    align_wpos(&mut bytes, 4);
    assert_eq!(bytes.get_wpos(), 0);
    assert_eq!(bytes.into_vec(), vec![]);

    let mut bytes = ByteBuffer::new();
    bytes.write_bytes(&[1, 2, 3]);
    align_wpos(&mut bytes, 4);
    assert_eq!(bytes.get_wpos(), 4);
    assert_eq!(bytes.into_vec(), vec![1, 2, 3, 0]);

    let mut bytes = ByteBuffer::new();
    bytes.write_bytes(&[1, 2, 3, 4, 5]);
    align_wpos(&mut bytes, 8);
    assert_eq!(bytes.get_wpos(), 8);
    assert_eq!(bytes.into_vec(), vec![1, 2, 3, 4, 5, 0, 0, 0]);
  }

  #[test]
  fn test_read_0term_str_from_buffer_valid() {
    let buf = b"hello\0world";
    assert_eq!(read_0term_str_from_buffer(buf, 0).unwrap(), "hello");
    assert_eq!(read_0term_str_from_buffer(buf, 6).unwrap(), "world");
  }

  #[test]
  fn test_read_0term_str_from_buffer_missing_terminator_reads_to_end() {
    let buf = b"abc";
    assert_eq!(read_0term_str_from_buffer(buf, 0).unwrap(), "abc");
  }

  #[test]
  fn test_read_0term_str_from_buffer_empty_string() {
    let buf = b"\0hello";
    assert_eq!(read_0term_str_from_buffer(buf, 0).unwrap(), "");
  }

  #[test]
  fn test_read_0term_str_from_buffer_bad_utf8() {
    let buf: &[u8] = &[0x80, 0x81, 0];
    assert!(read_0term_str_from_buffer(buf, 0).is_err());
  }

  #[test]
  fn test_read_0term_str_from_buffer_offset_past_end() {
    let buf = b"hi";
    assert!(read_0term_str_from_buffer(buf, 5).is_err());
  }

  #[test]
  fn test_slice_reader_valid_and_bounds() {
    let buf = [0x12, 0x34, 0x56, 0x78, b'o', b'k', 0];
    let reader = SliceReader::new(&buf);
    assert_eq!(reader.len(), 7);
    assert!(!reader.is_empty());
    assert_eq!(reader.read_u8(0), Some(0x12));
    assert_eq!(reader.read_u8(7), None);
    assert_eq!(reader.read_u16_be(0), Some(0x1234));
    assert_eq!(reader.read_u16_be(6), None);
    assert_eq!(reader.read_u32_be(0), Some(0x12345678));
    assert_eq!(reader.read_u32_be(4), None);
    assert_eq!(reader.read_array::<4>(0), Some([0x12, 0x34, 0x56, 0x78]));
    assert_eq!(reader.read_array::<8>(0), None);
    assert_eq!(reader.slice(1, 2), Some(&[0x34, 0x56][..]));
    assert_eq!(reader.slice(usize::MAX, 1), None);
    assert_eq!(reader.slice_from(7), Some(&[][..]));
    assert_eq!(reader.slice_from(8), None);
    assert_eq!(reader.slice_after_offset(12, 10, 2), Some(&[0x56, 0x78][..]));
    assert_eq!(reader.slice_after_offset(9, 10, 2), None);
    assert_eq!(reader.slice_from_offset(10, 10), Some(&buf[..]));
    assert_eq!(reader.slice_from_offset(5, 10), None);
    assert_eq!(reader.read_0term_str(4).unwrap(), "ok");
    assert!(reader.read_0term_str(7).is_err());
  }
}
