#include "pcm_ingress.cpp"
#include <algorithm>
#include <cassert>
#include <cmath>
#include <limits>
#include <vector>
static std::vector<unsigned char> last;static uint64_t calls=0;
static int accept(void*,uint64_t seq,uint32_t channels,const unsigned char*data,size_t bytes){assert(seq==calls++);assert(channels==2);last.assign(data,data+bytes);return 0;}

struct Output {
 HANDLE ready = CreateEventW(nullptr, TRUE, FALSE, nullptr);
 std::atomic<uint32_t> calls{0};
 float expected;
 explicit Output(float value) : expected(value) { assert(ready); }
 ~Output() { CloseHandle(ready); }
};

static int accept_source(void* context, uint64_t seq, uint32_t channels, const unsigned char* data, size_t bytes) {
 auto& output = *static_cast<Output*>(context);
 assert(seq == output.calls.load());
 assert(channels == 2 && bytes == 2 * (32 + 480 * sizeof(float)));
 for (uint32_t sample = 0; sample < 480; ++sample) {
  float left, right;
  memcpy(&left, data + 64 + sample * sizeof(float), sizeof(float));
  memcpy(&right, data + 64 + (480 + sample) * sizeof(float), sizeof(float));
  assert(left == output.expected && right == -output.expected);
 }
 ++output.calls;
 SetEvent(output.ready);
 return 0;
}

struct Source {
 wchar_t mappingName[80]{}, eventName[80]{};
 HANDLE mapping, event;
 PcmRing* ring;
 Output output;
 void* ingress;

 Source(uint32_t lane, float value) : output(value) {
  swprintf(mappingName, 80, L"Local\\NSP-ingress-test-%lu-%u", GetCurrentProcessId(), lane);
  swprintf(eventName, 80, L"%ls-ready", mappingName);
  mapping = CreateFileMappingW(INVALID_HANDLE_VALUE, nullptr, PAGE_READWRITE, 0, sizeof(PcmRing), mappingName);
  event = CreateEventW(nullptr, FALSE, FALSE, eventName);
  assert(mapping && event);
  ring = static_cast<PcmRing*>(MapViewOfFile(mapping, FILE_MAP_WRITE, 0, 0, sizeof(PcmRing)));
  assert(ring);
  ring->magic = PCM_MAGIC;
  ring->version = PCM_RING_VERSION;
  ring->slots = PCM_SLOTS;
  ring->slotBytes = sizeof(PcmSlot);
  ingress = nsp_pcm_ingress_open(mappingName, eventName, &output, accept_source);
  assert(ingress);
 }

 void publish(uint32_t index, uint64_t firstFrame, uint32_t frames) {
  auto& slot = ring->blocks[index];
  assert(InterlockedCompareExchange(&slot.ready, 0, 0) == 0);
  slot.descriptor = {sizeof(PcmDescriptor), 123, 456, 1, 48000, 2, 3, frames, 99, firstFrame};
  for (uint32_t sample = 0; sample < frames; ++sample) {
   slot.pcm[sample * 2] = output.expected;
   slot.pcm[sample * 2 + 1] = -output.expected;
  }
  InterlockedExchange(&slot.ready, 1);
  assert(SetEvent(event));
 }

 ~Source() {
  nsp_pcm_ingress_close(ingress);
  UnmapViewOfFile(ring);
  CloseHandle(event);
  CloseHandle(mapping);
 }
};

static void test_independent_rings() {
 Source first(8, 0.125f);
 Source second(9, 0.5f);
 first.publish(0, 0, 300);
 second.publish(0, 0, 480);
 assert(WaitForSingleObject(second.output.ready, 5000) == WAIT_OBJECT_0);
 assert(first.output.calls == 0);
 first.publish(1, 300, 180);
 assert(WaitForSingleObject(first.output.ready, 5000) == WAIT_OBJECT_0);
 assert(first.output.calls == 1 && second.output.calls == 1);
}

static int accept_lease(void* context, uint64_t seq, uint32_t, const unsigned char*, size_t,
                        uint64_t captureNs, uint64_t lease) {
 auto& leases = *static_cast<std::vector<uint64_t>*>(context);
 assert(captureNs == 0 && seq == leases.size());
 leases.push_back(lease);
 return 0;
}

static void test_source_leases() {
 PcmIngress ingress;
 std::vector<uint64_t> leases;
 ingress.pipeline = &leases;
 ingress.submitLeased = accept_lease;
 std::array<float, 480 * 2> samples{};
 PcmDescriptor descriptor{sizeof(PcmDescriptor), 1, 2, 1, 48000, 2, 3, 480, 3, 0};
 assert(ingress.consume(descriptor, samples.data()));
 descriptor.firstSourceFrame = 960;
 assert(ingress.consume(descriptor, samples.data()));
 descriptor.generation++;
 descriptor.firstSourceFrame = 0;
 assert(ingress.consume(descriptor, samples.data()));
 assert((leases == std::vector<uint64_t>{1, 1, 2}));
}

struct CapturedPackets {
 std::vector<uint64_t> seqs;
 std::vector<uint64_t> leases;
 std::vector<uint32_t> channelCounts;
 std::vector<std::vector<uint32_t>> bedTypes;
 std::vector<std::vector<std::vector<float>>> channels;
};

static int capture_packet(void* context, uint64_t seq, uint32_t chCount, const unsigned char* data, size_t bytes,
                          uint64_t, uint64_t lease) {
 auto& out = *static_cast<CapturedPackets*>(context);
 assert(bytes == chCount * (32 + 480 * sizeof(float)));
 out.seqs.push_back(seq);
 out.leases.push_back(lease);
 out.channelCounts.push_back(chCount);
 std::vector<uint32_t> types(chCount);
 std::vector<std::vector<float>> planar(chCount, std::vector<float>(480));
 for (uint32_t c = 0; c < chCount; ++c) {
  uint32_t frames = 0;
  memcpy(&frames, data + c * 32 + 4, 4);
  assert(frames == 480);
  memcpy(&types[c], data + c * 32 + 8, 4);
  memcpy(planar[c].data(), data + chCount * 32 + c * 480 * sizeof(float), 480 * sizeof(float));
 }
 out.bedTypes.push_back(std::move(types));
 out.channels.push_back(std::move(planar));
 return 0;
}

static double goertzel_power(const std::vector<float>& samples, double freqHz, double sampleRate) {
 const size_t n = samples.size();
 constexpr double kTwoPi = 6.283185307179586476925286766559;
 const double omega = kTwoPi * freqHz / sampleRate;
 const double coeff = 2.0 * std::cos(omega);
 double s0 = 0.0, s1 = 0.0, s2 = 0.0;
 for (size_t i = 0; i < n; ++i) {
  // Hann window suppresses spectral leakage well below -60 dB.
  const double w = 0.5 * (1.0 - std::cos(kTwoPi * static_cast<double>(i) / static_cast<double>(n - 1)));
  s0 = samples[i] * w + coeff * s1 - s2;
  s2 = s1;
  s1 = s0;
 }
 const double power = s1 * s1 + s2 * s2 - coeff * s1 * s2;
 return power > 0.0 ? power : 1e-30;
}

static void test_layout_beacons() {
 static constexpr std::array<uint32_t, 12> kCroksorBedTypes = {
  2, 4, 8, 16, 32, 64, 128, 256, 512, 1024, 2048, 4096
 };
 auto is_croksor_bed = [&](uint32_t t) {
  for (uint32_t b : kCroksorBedTypes) if (b == t) return true;
  return false;
 };
 struct LayoutCase {
  const char* name;
  uint32_t mask;
  uint32_t inChannels;
  std::vector<uint32_t> expectedBeds;
  bool folded;
  // For each input channel c, expected output channel indices receiving beacon c.
  std::vector<std::vector<uint32_t>> expectedTargets;
 };
 const std::vector<uint32_t> kCore714Beds = {2, 4, 8, 16, 128, 256, 32, 64, 512, 1024, 2048, 4096};
 const std::vector<LayoutCase> layouts = {
  {"mono", 0x4u, 1, {8}, false, {{0}}},
  {"stereo", 0x3u, 2, {2, 4}, false, {{0}, {1}}},
  {"5.1", 0x3fu, 6, {2, 4, 8, 16, 128, 256}, false, {{0}, {1}, {2}, {3}, {4}, {5}}},
  {"7.1.4", 0x2d63fu, 12, kCore714Beds, false, {{0}, {1}, {2}, {3}, {4}, {5}, {6}, {7}, {8}, {9}, {10}, {11}}},
  // 9.1.6-14ch (0x2d6ff): FLC (in 6) -> FL (0) + C (2), FRC (in 7) -> FR (1) + C (2).
  {"9.1.6-14ch", 0x2d6ffu, 14, kCore714Beds, true,
   {{0}, {1}, {2}, {3}, {4}, {5}, {0, 2}, {1, 2}, {6}, {7}, {8}, {9}, {10}, {11}}},
  // 9.1.6-16ch (0x3f6ff): FLC -> FL+C, FRC -> FR+C, TFC (in 11) -> TFL (8) + TFR (9), TBC (in 14) -> TBL (10) + TBR (11).
  {"9.1.6-16ch", 0x3f6ffu, 16, kCore714Beds, true,
   {{0}, {1}, {2}, {3}, {4}, {5}, {0, 2}, {1, 2}, {6}, {7}, {8}, {8, 9}, {9}, {10}, {10, 11}, {11}}},
 };
 static constexpr double kPrimes[16] = {
  311.0, 419.0, 521.0, 631.0, 733.0, 839.0, 941.0, 1049.0,
  1151.0, 1259.0, 1361.0, 1471.0, 1579.0, 1693.0, 1789.0, 1901.0
 };
 constexpr double kTwoPi = 6.283185307179586476925286766559;
 for (const auto& layout : layouts) {
  const uint32_t inCh = layout.inChannels;
  const uint32_t outCh = static_cast<uint32_t>(layout.expectedBeds.size());
  assert(static_cast<uint32_t>(__builtin_popcount(layout.mask)) == inCh);
  assert(outCh <= PCM_BED_MAX_CHANNELS);
  PcmIngress ingress;
  CapturedPackets captured;
  ingress.pipeline = &captured;
  ingress.submitLeased = capture_packet;
  constexpr uint32_t totalBlocks = 10;
  constexpr uint32_t blockFrames = 480;
  std::vector<float> interleaved(blockFrames * inCh);
  for (uint32_t b = 0; b < totalBlocks; ++b) {
   for (uint32_t f = 0; f < blockFrames; ++f) {
    const double t = static_cast<double>(b * blockFrames + f) / 48000.0;
    for (uint32_t c = 0; c < inCh; ++c) {
     interleaved[f * inCh + c] = static_cast<float>(0.5 * std::sin(kTwoPi * kPrimes[c] * t));
    }
   }
   PcmDescriptor d{sizeof(PcmDescriptor), 10, 20, 1, 48000, inCh, layout.mask, blockFrames, 0x100, b * blockFrames};
   assert(ingress.consume(d, interleaved.data()));
  }
  assert(captured.seqs.size() == totalBlocks);
  assert(ingress.gaps.load() == 0 && ingress.unsupported.load() == 0 && ingress.error.load() == 0);
  assert(ingress.downmixedBlocks.load() == (layout.folded ? totalBlocks : 0));
  for (uint32_t b = 0; b < totalBlocks; ++b) {
   assert(captured.seqs[b] == b);
   assert(captured.channelCounts[b] == outCh);
   assert(captured.bedTypes[b] == layout.expectedBeds);
   for (uint32_t t : captured.bedTypes[b]) assert(is_croksor_bed(t));
  }
  std::vector<std::vector<float>> concat(outCh);
  for (uint32_t b = 0; b < totalBlocks; ++b) {
   for (uint32_t c = 0; c < outCh; ++c) {
    concat[c].insert(concat[c].end(), captured.channels[b][c].begin(), captured.channels[b][c].end());
   }
  }
  for (uint32_t inIdx = 0; inIdx < inCh; ++inIdx) {
   const auto& targets = layout.expectedTargets[inIdx];
   for (uint32_t outIdx = 0; outIdx < outCh; ++outIdx) {
    const bool isTarget = std::find(targets.begin(), targets.end(), outIdx) != targets.end();
    const double power = goertzel_power(concat[outIdx], kPrimes[inIdx], 48000.0);
    if (isTarget) {
     assert(power > 1.0);
    } else {
     // Compare bleed against the target channel's power for this beacon.
     const double refPower = goertzel_power(concat[targets[0]], kPrimes[inIdx], 48000.0);
     const double sepDb = 10.0 * std::log10(refPower / power);
     assert(sepDb >= 60.0);
    }
   }
  }
 }

 // Verify 14ch -> 16ch -> unknown mask (0x40000) -> 48kHz stereo -> 44.1kHz 16ch continuity.
 {
  PcmIngress ingress;
  CapturedPackets captured;
  ingress.pipeline = &captured;
  ingress.submitLeased = capture_packet;
  std::vector<float> buf14(480 * 14, 0.125f);
  std::vector<float> buf16(480 * 16, 0.25f);
  std::vector<float> bufUnknown(480, 0.5f);
  std::vector<float> bufStereo(480 * 2, 0.5f);
  PcmDescriptor d14{sizeof(PcmDescriptor), 1, 2, 1, 48000, 14, 0x2d6ffu, 480, 1, 0};
  assert(ingress.consume(d14, buf14.data()));
  PcmDescriptor d16{sizeof(PcmDescriptor), 1, 2, 2, 48000, 16, 0x3f6ffu, 480, 1, 0};
  assert(ingress.consume(d16, buf16.data()));
  PcmDescriptor dBad{sizeof(PcmDescriptor), 1, 2, 3, 48000, 1, 0x40000u, 480, 1, 0};
  assert(ingress.consume(dBad, bufUnknown.data()));
  assert(ingress.unsupported.load() == 1);
  PcmDescriptor dStereo{sizeof(PcmDescriptor), 1, 2, 4, 48000, 2, 0x3u, 480, 1, 0};
  assert(ingress.consume(dStereo, bufStereo.data()));
  assert(ingress.error.load() == 0);
  assert(captured.seqs.size() == 3);
  assert(captured.channelCounts[0] == 12 && captured.channelCounts[1] == 12 && captured.channelCounts[2] == 2);
  assert(captured.bedTypes[0] == kCore714Beds && captured.bedTypes[1] == kCore714Beds);
  assert((captured.bedTypes[2] == std::vector<uint32_t>{2, 4}));
  assert(ingress.downmixedBlocks.load() == 2);
  char statsJson[1024]{};
  nsp_pcm_ingress_stats(&ingress, statsJson, sizeof(statsJson));
  assert(strstr(statsJson, "\"downmixedBlocks\":2") != nullptr);
  assert(strstr(statsJson, "\"unsupported\":1") != nullptr);
 }
}

static void test_resampling_accuracy() {
 constexpr double kTwoPi = 6.283185307179586476925286766559;
 for (uint32_t inRate : {44100u, 96000u}) {
  PcmIngress ingress;
  CapturedPackets captured;
  ingress.pipeline = &captured;
  ingress.submitLeased = capture_packet;
  const uint32_t chunkFrames = (inRate == 44100u) ? 441u : 960u;
  const uint32_t totalChunks = 100; // 1.0 second
  std::vector<float> interleaved(chunkFrames * 2);
  uint64_t cursor = 0;
  for (uint32_t chunk = 0; chunk < totalChunks; ++chunk) {
   for (uint32_t f = 0; f < chunkFrames; ++f) {
    const double t = static_cast<double>(cursor + f) / static_cast<double>(inRate);
    const float s = static_cast<float>(0.5 * std::sin(kTwoPi * 1000.0 * t));
    interleaved[f * 2] = s;
    interleaved[f * 2 + 1] = -s;
   }
   PcmDescriptor d{sizeof(PcmDescriptor), 11, 22, 1, inRate, 2, 0x3u, chunkFrames, 0x200, cursor};
   assert(ingress.consume(d, interleaved.data()));
   cursor += chunkFrames;
  }
  assert(ingress.gaps.load() == 0 && ingress.unsupported.load() == 0);
  assert(captured.seqs.size() >= 95);
  for (size_t i = 0; i < captured.seqs.size(); ++i) {
   assert(captured.seqs[i] == i);
   assert(captured.leases[i] == 1);
  }
  // Skip first 2 blocks of sinc startup transient, analyze steady-state 48 kHz output.
  std::vector<float> left;
  for (size_t i = 2; i < captured.channels.size(); ++i) {
   left.insert(left.end(), captured.channels[i][0].begin(), captured.channels[i][0].end());
  }
  double bestFreq = 0.0, bestPower = -1.0;
  for (double f = 990.0; f <= 1010.0; f += 0.25) {
   const double p = goertzel_power(left, f, 48000.0);
   if (p > bestPower) { bestPower = p; bestFreq = f; }
  }
  assert(std::abs(bestFreq - 1000.0) <= 1.0);
 }
}

static void test_nan_inf_continuity() {
 PcmIngress ingress;
 CapturedPackets captured;
 ingress.pipeline = &captured;
 ingress.submitLeased = capture_packet;
 constexpr uint32_t ch = 6;
 constexpr uint32_t mask51 = 0x3fu;
 std::vector<float> first(300 * ch);
 for (uint32_t f = 0; f < 300; ++f) {
  for (uint32_t c = 0; c < ch; ++c) first[f * ch + c] = static_cast<float>((f + 1) * 0.001 + c * 0.01);
 }
 PcmDescriptor d1{sizeof(PcmDescriptor), 33, 44, 1, 48000, ch, mask51, 300, 0x300, 0};
 assert(ingress.consume(d1, first.data()));
 assert(ingress.fill == 300 && ingress.gaps.load() == 0 && captured.seqs.empty());

 std::vector<float> second(180 * ch);
 for (uint32_t f = 0; f < 180; ++f) {
  for (uint32_t c = 0; c < ch; ++c) second[f * ch + c] = static_cast<float>((300 + f + 1) * 0.001 + c * 0.01);
 }
 second[100 * ch + 0] = std::numeric_limits<float>::quiet_NaN();
 second[100 * ch + 1] = std::numeric_limits<float>::infinity();
 second[100 * ch + 2] = -std::numeric_limits<float>::infinity();
 PcmDescriptor d2{sizeof(PcmDescriptor), 33, 44, 1, 48000, ch, mask51, 180, 0x300, 300};
 assert(ingress.consume(d2, second.data()));

 assert(ingress.sanitizedSamples.load() == 3);
 assert(ingress.gaps.load() == 0);
 assert(ingress.unsupported.load() == 0);
 assert(ingress.expected == 480);
 assert(ingress.fill == 0);
 assert(captured.seqs.size() == 1 && captured.seqs[0] == 0);
 for (uint32_t f = 0; f < 300; ++f) {
  for (uint32_t c = 0; c < ch; ++c) {
   assert(captured.channels[0][c][f] == first[f * ch + c]);
  }
 }
 assert(captured.channels[0][0][400] == 0.0f);
 assert(captured.channels[0][1][400] == 0.0f);
 assert(captured.channels[0][2][400] == 0.0f);
 assert(captured.channels[0][3][400] == second[100 * ch + 3]);
 assert(captured.channels[0][4][400] == second[100 * ch + 4]);
 assert(captured.channels[0][5][400] == second[100 * ch + 5]);

 char statsJson[1024]{};
 nsp_pcm_ingress_stats(&ingress, statsJson, sizeof(statsJson));
 assert(strstr(statsJson, "\"sanitizedSamples\":3") != nullptr);
 assert(strstr(statsJson, "\"discontinuities\":0") != nullptr);

 // Subsequent clean packet continues without any discontinuity.
 std::vector<float> third(480 * ch, 0.125f);
 PcmDescriptor d3{sizeof(PcmDescriptor), 33, 44, 1, 48000, ch, mask51, 480, 0x300, 480};
 assert(ingress.consume(d3, third.data()));
 assert(ingress.gaps.load() == 0 && captured.seqs.size() == 2 && captured.seqs[1] == 1);
}

int main(){
 test_source_leases();
 test_layout_beacons();
 test_resampling_accuracy();
 test_nan_inf_continuity();
 PcmIngress adapter;adapter.submit=accept;adapter.pipeline=(void*)1;
 PcmDescriptor d{sizeof(PcmDescriptor),123,456,1,48000,2,3,300,99,0,1,2,0,1,0};
 float first[600],second[360];for(int i=0;i<300;i++){first[i*2]=i*.001f;first[i*2+1]=-i*.001f;}for(int i=0;i<180;i++){second[i*2]=(i+300)*.001f;second[i*2+1]=-(i+300)*.001f;}
 assert(adapter.consume(d,first)&&calls==0);d.frames=180;d.firstSourceFrame=300;assert(adapter.consume(d,second)&&calls==1);
 uint32_t type=0;memcpy(&type,last.data()+8,4);assert(type==2);memcpy(&type,last.data()+40,4);assert(type==4);
 for(int i=0;i<480;i++){float l,r;memcpy(&l,last.data()+64+i*4,4);memcpy(&r,last.data()+64+480*4+i*4,4);assert(l==i*.001f&&r==-i*.001f);}
 d.frames=300;d.firstSourceFrame=480;assert(adapter.consume(d,first));d.generation++;d.frames=180;d.firstSourceFrame=0;assert(adapter.consume(d,second)&&calls==1&&adapter.fill==180);
 d.sampleRate=22050;assert(adapter.consume(d,second)&&adapter.unsupported==1);
 test_independent_rings();
 puts("PASS split-block reassembly, stereo bed labels, bit-exact planar PCM, generation reset and unsupported rate rejection");
 puts("PASS layout beacons (mono, stereo, 5.1, 7.1.4, 9.1.6), 44.1/96 kHz sinc resampling, and NaN/Inf continuity");
 puts("PASS independent named-ring workers assemble and emit separate PCM blocks");
}
