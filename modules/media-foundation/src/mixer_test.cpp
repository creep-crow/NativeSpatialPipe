// SPDX-License-Identifier: Apache-2.0
// Differential reference deliberately retains the original sample-first loop.
#ifdef _WIN32
#include "decoder.h"
#include "spatial_submit.h"
#else
#include "../include/nsp_decoder.h"
#endif
#include "drc_config.h"
#include "spatial_mixer.h"
#include "spsc_ring.h"
#include <atomic>
#include <cassert>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fstream>
#include <map>
#include <memory>
#include <new>
#include <thread>
#include <vector>
static_assert(sizeof(NspFrame) == 64, "NspFrame ABI size mismatch");
static_assert(sizeof(NspFrameLoudness) == 16,
              "NspFrameLoudness ABI size mismatch");
static std::atomic<uint64_t> allocations{0};
void *operator new(size_t n) {
  allocations++;
  if (auto *p = malloc(n ? n : 1))
    return p;
  throw std::bad_alloc();
}
void operator delete(void *p) noexcept { free(p); }
void operator delete(void *p, size_t) noexcept { free(p); }
struct Frame {
  NspFrame view{};
  NspFrameLoudness loudness{1.f, 0, NSP_DIALOGUE_LEVEL_NONE, 0};
  uint64_t start = 0;
  NspOwnedFrame *owner = nullptr;
};
static bool fallbackBeds = false;
static uint64_t key(uint8_t label, uint32_t id) {
  if (label == 24)
    return (1ull << 32) | id;
  if (fallbackBeds)
    return (1ull << 32) | (0x80000000u + label);
  return label == 23 ? 3 : label;
}
static std::array<double, 3> fixed(uint8_t label) {
  return SpatialMixer::fixedPosition(label);
}
struct Reference {
  using Pose = SpatialMixer::Pose;
  std::map<uint32_t, Pose> poses;
  std::map<uint64_t, std::vector<float>> pcm;
  std::map<uint64_t, std::array<float, 3>> positions;
  std::array<uint8_t, 160> labels{};
  std::array<uint32_t, 160> ids{};
  uint32_t channels = 0;
  std::atomic<uint64_t> nonzero{0};
  uint64_t calculations = 0;
  bool drcEnabled = false;
  double drcFromGain = 1., drcGain = 1.;
  int64_t drcAt = 0;
  uint32_t drcRamp = 0;
  uint64_t drcAppliedStart = UINT64_MAX;
  static double t(int64_t s, const Pose &p) {
    return p.ramp ? std::clamp(double(s - p.at) / p.ramp, 0., 1.) : 1.;
  }
  static std::array<double, 3> positionAt(const Pose &p, int64_t s) {
    double b = t(s, p);
    return {p.from[0] + (p.position[0] - p.from[0]) * b,
            p.from[1] + (p.position[1] - p.from[1]) * b,
            p.from[2] + (p.position[2] - p.from[2]) * b};
  }
  static double gainAt(const Pose &p, int64_t s) {
    return p.fromGain + (p.gain - p.fromGain) * t(s, p);
  }
  double drcGainAt(int64_t s) const {
    if (!drcEnabled)
      return 1.;
    double b = drcRamp ? std::clamp(double(s - drcAt) / drcRamp, 0., 1.) : 1.;
    return drcFromGain + (drcGain - drcFromGain) * b;
  }
  static std::array<float, 3> windows(const std::array<double, 3> &p) {
    return {float(p[0]), float(p[2]), float(-p[1])};
  }
  void apply(const Frame &frame, uint32_t &event, uint64_t sample) {
    auto &f = frame.view;
    while (event < f.event_count && f.events[event].sample_pos <= sample) {
      auto &e = f.events[event++];
      auto &p = poses[e.id];
      p.from = positionAt(p, e.sample_pos);
      p.fromGain = gainAt(p, e.sample_pos);
      p.position = (e.flags & 1)
                       ? std::array<double, 3>{e.pos[0], e.pos[1], e.pos[2]}
                       : p.from;
      p.gain = e.gain_db <= -128.f ? 0. : pow(10., e.gain_db / 20.);
      p.at = e.sample_pos;
      p.ramp = e.ramp;
      p.size = {e.size[0], e.size[1], e.size[2]};
    }
  }
  void cycle(const std::vector<Frame> &frames, size_t &index,
             std::vector<uint32_t> &events, int64_t cursor, uint32_t n) {
    positions.clear();
    for (auto &[id, buffer] : pcm)
      buffer.assign(n, 0);
    for (uint32_t k = 0; k < n; k++) {
      int64_t sample = cursor + k;
      if (sample < 0)
        continue;
      while (index < frames.size() &&
             frames[index].start + frames[index].view.samples <=
                 uint64_t(sample)) {
        apply(frames[index], events[index],
              frames[index].start + frames[index].view.samples);
        index++;
      }
      if (index == frames.size() || uint64_t(sample) < frames[index].start)
        continue;
      auto &frame = frames[index];
      auto &f = frame.view;
      apply(frame, events[index], sample);
      bool known = true;
      for (uint32_t ch = 0; ch < f.channels; ch++)
        known &= f.labels[ch] != 255;
      bool newSegment = (f.reserved & NSP_FRAME_FLAG_NEW_SEGMENT) != 0;
      if (known) {
        channels = f.channels;
        for (uint32_t ch = 0; ch < channels; ch++) {
          labels[ch] = f.labels[ch];
          ids[ch] = UINT32_MAX;
        }
        for (uint32_t j = 0; j < f.object_count; j++)
          ids[f.objects[j].channel] = f.objects[j].id;
      }
      if (!known && (newSegment || channels != f.channels)) {
        for (size_t future = index + 1; future < frames.size(); future++) {
          auto &next = frames[future].view;
          if (next.reserved & NSP_FRAME_FLAG_NEW_SEGMENT)
            break;
          bool complete = next.channels == f.channels;
          for (uint32_t ch = 0; ch < next.channels; ch++)
            complete &= next.labels[ch] != 255;
          if (complete) {
            channels = next.channels;
            for (uint32_t ch = 0; ch < channels; ch++) {
              labels[ch] = next.labels[ch];
              ids[ch] = UINT32_MAX;
            }
            for (uint32_t j = 0; j < next.object_count; j++)
              ids[next.objects[j].channel] = next.objects[j].id;
            break;
          }
        }
      }
      assert(channels == f.channels);
      if (drcEnabled && drcAppliedStart != frame.start) {
        double current = drcGainAt(int64_t(frame.start));
        double target = (frame.loudness.drc_gain > 0.f &&
                         std::isfinite(frame.loudness.drc_gain))
                            ? double(frame.loudness.drc_gain)
                            : 1.;
        drcFromGain = current;
        drcGain = target;
        drcAt = int64_t(frame.start);
        drcRamp = frame.loudness.drc_ramp_duration;
        drcAppliedStart = frame.start;
      }
      bool hasLfe = false, hasLfe2 = false;
      if (!fallbackBeds) {
        for (uint32_t ch = 0; ch < f.channels; ch++) {
          hasLfe |= labels[ch] == 3;
          hasLfe2 |= labels[ch] == 23;
        }
      }
      bool dualLfe = hasLfe && hasLfe2;
      for (uint32_t ch = 0; ch < f.channels; ch++) {
        auto id = key(labels[ch], ids[ch]);
        auto [it, inserted] = pcm.try_emplace(id);
        if (inserted)
          it->second.assign(n, 0);
        if (labels[ch] == 24 || fallbackBeds) {
          positions[id] =
              windows(labels[ch] == 24 ? positionAt(poses[ids[ch]], sample)
                                       : fixed(labels[ch]));
          calculations++;
        }
        float value =
            f.pcm[size_t(sample - frame.start) * f.channels + ch] / 8388608.f;
        uint32_t poseId =
            labels[ch] == 24 ? ids[ch] : (NSP_BED_EVENT_ID_FLAG | ch);
        value *= gainAt(poses[poseId], sample);
        if (drcEnabled)
          value *= drcGainAt(sample);
        if (dualLfe && (labels[ch] == 3 || labels[ch] == 23))
          value *= 0.5f;
        it->second[k] += value;
        if (value != 0)
          nonzero++;
      }
    }
  }
};
struct Buffers {
  std::vector<float> data;
  Buffers() : data(size_t(SpatialMixer::maxSignals) * 4096) {};
};
static void optimizedCycle(SpatialMixer &mix, Buffers &buffers,
                           const std::vector<Frame> &frames, size_t &index,
                           std::vector<uint32_t> &events, int64_t cursor,
                           uint32_t n, uint64_t &nonzero) {
  mix.beginCycle();
  auto prepare = [&](SpatialMixer::Slot &s) {
    s.buffer = buffers.data.data() + size_t(&s - mix.slots.data()) * 4096;
    memset(s.buffer, 0, n * 4);
  };
  for (uint32_t i = 0; i < mix.slotCount; i++)
    if (mix.slots[i].inUse)
      prepare(mix.slots[i]);
  uint32_t k = 0;
  while (k < n) {
    int64_t sample = cursor + k;
    if (sample < 0) {
      k += uint32_t(std::min<uint64_t>(n - k, -sample));
      continue;
    }
    while (index < frames.size() &&
           frames[index].start + frames[index].view.samples <=
               uint64_t(sample)) {
      assert(mix.skipFrame(frames[index].view, frames[index].start,
                           events[index], &frames[index].loudness));
      index++;
    }
    if (index == frames.size())
      break;
    const auto &frame = frames[index];
    const auto &f = frame.view;
    if (uint64_t(sample) < frame.start) {
      k += uint32_t(std::min<uint64_t>(n - k, frame.start - sample));
      continue;
    }
    auto future = [&](size_t offset, NspFrame &out) {
      if (index + offset + 1 >= frames.size())
        return false;
      out = frames[index + offset + 1].view;
      return true;
    };
    auto resolve = [&](uint8_t label, uint32_t id) {
      auto *s = mix.slot(key(label, id), label == 24 || fallbackBeds, label);
      if (s && !s->buffer)
        prepare(*s);
      return s;
    };
    assert(mix.prepare(f, frame.start, future, resolve, fixed));
    uint32_t offset = uint32_t(sample - frame.start),
             count = std::min(n - k, f.samples - offset);
    assert(mix.render(f, frame.start, events[index], offset, count, k, nonzero,
                      &frame.loudness));
    k += count;
  }
  mix.finishCycle();
  mix.retireInactive();
}
static void differential(const std::vector<Frame> &frames, uint32_t period,
                         const char *label, bool drc = false) {
  auto mix = std::make_unique<SpatialMixer>();
  mix->drcEnabled = drc;
  Buffers buffers;
  Reference reference;
  reference.drcEnabled = drc;
  size_t oldIndex = 0, newIndex = 0;
  std::vector<uint32_t> oldEvents(frames.size()), newEvents(frames.size());
  uint64_t nonzero = 0, cycles = 0;
  uint64_t end = frames.back().start + frames.back().view.samples;
  for (int64_t cursor = -23; cursor < int64_t(end + period); cursor += period) {
    reference.cycle(frames, oldIndex, oldEvents, cursor, period);
    uint64_t before = allocations.load();
    optimizedCycle(*mix, buffers, frames, newIndex, newEvents, cursor, period,
                   nonzero);
    assert(allocations.load() == before);
    assert(oldIndex == newIndex && oldEvents == newEvents);
    assert(reference.nonzero == nonzero);
    for (uint32_t i = 0; i < mix->slotCount; i++) {
      auto &s = mix->slots[i];
      if (!s.inUse)
        continue;
      auto found = reference.pcm.find(s.key);
      assert(found != reference.pcm.end());
      assert(memcmp(s.buffer, found->second.data(), period * 4) == 0);
      auto position = reference.positions.find(s.key);
      assert(s.positioned == (position != reference.positions.end()));
      if (s.positioned)
        assert(memcmp(s.position.data(), position->second.data(), 12) == 0);
    }
    for (auto &[id, p] : reference.poses) {
      auto *next = mix->pose(id);
      assert(next);
      assert(next->value.size == p.size);
    }
    cycles++;
  }
  printf(
      "{\"case\":\"%s\",\"period\":%u,\"cycles\":%llu,\"pcmAndMetadataExact\":"
      "true,\"kernelHeapAllocations\":0,\"referencePositionCalculations\":%llu,"
      "\"optimizedPositionCalculations\":%llu,\"routeBuilds\":%llu,"
      "\"mappingChecks\":%llu}\n",
      label, period, (unsigned long long)cycles,
      (unsigned long long)reference.calculations,
      (unsigned long long)mix->positionCalculations,
      (unsigned long long)mix->routeBuilds,
      (unsigned long long)mix->mappingChecks);
}
struct Synthetic {
  std::vector<std::vector<int32_t>> pcm;
  std::vector<std::vector<uint8_t>> labels;
  std::vector<std::vector<NspObject>> objects;
  std::vector<std::vector<NspEvent>> events;
  std::vector<Frame> frames;
  Synthetic(uint32_t channels, uint32_t frameSamples, bool unknown,
            bool mutation) {
    uint32_t seed = 123;
    uint64_t at = 0;
    const uint32_t frameCount = 17;
    pcm.resize(frameCount);
    labels.resize(frameCount);
    objects.resize(frameCount);
    events.resize(frameCount);
    frames.resize(frameCount);
    for (uint32_t f = 0; f < frameCount; f++) {
      auto &data = pcm[f];
      data.resize(size_t(channels) * frameSamples);
      for (auto &v : data) {
        seed = seed * 1664525 + 1013904223;
        v = (seed % 17) ? int32_t(seed % 1000001) - 500000 : 0;
      }
      bool missing = unknown && f < 3;
      labels[f].assign(channels, missing ? 255 : 24);
      if (!missing)
        labels[f][0] = 3;
      uint32_t change = mutation && f >= 8 ? 10000 : 0;
      for (uint32_t ch = 1; ch < channels; ch++)
        if (!missing)
          objects[f].push_back({100 + ch * 17 + change, ch});
      if (!missing)
        for (uint32_t time : {0u, frameSamples / 2, frameSamples})
          for (uint32_t ch = 1; ch < channels; ch++) {
            NspEvent e{};
            e.id = 100 + ch * 17 + change;
            e.sample_pos = at + time;
            e.flags = (time == frameSamples / 2) ? 0 : 1;
            e.pos[0] = .1 * int(ch % 5) - .2;
            e.pos[1] = .75;
            e.pos[2] = .03 * f;
            e.gain_db = float(-int((f + ch) % 13));
            e.ramp = frameSamples + 7;
            e.size[0] = .1;
            e.size[1] = .2;
            e.size[2] = .3;
            events[f].push_back(e);
          }
      auto &frame = frames[f];
      frame.start = at;
      frame.view = {data.data(),
                    labels[f].data(),
                    objects[f].data(),
                    events[f].data(),
                    0,
                    48000,
                    frameSamples,
                    channels,
                    uint32_t(objects[f].size()),
                    uint32_t(events[f].size()),
                    0};
      at += frameSamples;
    }
  }
};
static void ringTest() {
  SpscRing<uint64_t, 8> small;
  uint64_t value = 0;
  for (uint64_t i = 0; i < 8; i++)
    assert(small.push(i));
  assert(!small.push(9));
  assert(small.peek(value, 7) && value == 7);
  assert(!small.peek(value, 8));
  for (uint64_t i = 0; i < 8; i++) {
    assert(small.pop(value));
    assert(value == i);
  }
  assert(!small.pop(value));
  auto queue = std::make_unique<SpscRing<uint64_t, 1024>>();
  constexpr uint64_t count = 400000;
  std::thread producer([&] {
    for (uint64_t i = 0; i < count; i++)
      while (!queue->push(i))
        std::this_thread::yield();
  });
  for (uint64_t i = 0; i < count; i++) {
    while (!queue->pop(value))
      std::this_thread::yield();
    assert(value == i);
  }
  producer.join();
  assert(queue->producerSize() == 0);
  puts("{\"spscSequenceWrapAndBackpressurePassed\":true}");
}
#ifdef _WIN32
static void fixture(const wchar_t *dll, const wchar_t *path, uint32_t codec) {
  HMODULE module = LoadLibraryExW(dll, nullptr, LOAD_WITH_ALTERED_SEARCH_PATH);
  assert(module);
  auto create = (decltype(&nsp_decoder_create))GetProcAddress(
      module, "nsp_decoder_create");
  auto destroy = (decltype(&nsp_decoder_destroy))GetProcAddress(
      module, "nsp_decoder_destroy");
  auto push =
      (decltype(&nsp_decoder_push))GetProcAddress(module, "nsp_decoder_push");
  auto front =
      (decltype(&nsp_decoder_front))GetProcAddress(module, "nsp_decoder_front");
  auto take =
      (decltype(&nsp_decoder_take))GetProcAddress(module, "nsp_decoder_take");
  auto release =
      (decltype(&nsp_frame_release))GetProcAddress(module, "nsp_frame_release");
  auto start =
      (decltype(&nsp_frame_start))GetProcAddress(module, "nsp_frame_start");
  auto loudness = (decltype(&nsp_frame_loudness))GetProcAddress(
      module, "nsp_frame_loudness");
  assert(create && destroy && push && front && take && release && start);
  auto *decoder = create(codec);
  assert(decoder);
  std::ifstream file(path, std::ios::binary);
  char magic[4];
  uint32_t packets = 0;
  file.read(magic, 4);
  file.read((char *)&packets, 4);
  assert(!memcmp(magic, "BPK1", 4));
  std::vector<Frame> frames;
  for (uint32_t i = 0; i < packets; i++) {
    uint32_t n = 0;
    file.read((char *)&n, 4);
    assert(n && n <= 65536);
    std::vector<uint8_t> bytes(n);
    file.read((char *)bytes.data(), n);
    assert(file);
    assert(push(decoder, bytes.data(), n, 0) == 0);
    Frame frame;
    while (front(decoder, &frame.view) == 1) {
      frame.owner = take(decoder);
      assert(frame.owner);
      frame.start = start(frame.owner);
      if (loudness)
        assert(loudness(frame.owner, &frame.loudness) == 1);
      frames.push_back(frame);
    }
  }
  destroy(decoder);
  assert(!frames.empty());
  for (uint32_t period : {64u, 480u, 4096u})
    differential(frames, period, codec == 1 ? "joc-fixture" : "truehd-fixture");
  for (auto &f : frames)
    release(f.owner);
  FreeLibrary(module);
}
#endif
static void primaryBedFallbackCoordinatesTest() {
  struct Expected {
    uint8_t label;
    std::array<double, 3> adm;
    std::array<float, 3> win;
  };
  const Expected table[] = {
      {0, {-1, 1, 0}, {-1, 0, -1}},    // L
      {1, {1, 1, 0}, {1, 0, -1}},      // R
      {2, {0, 1, 0}, {0, 0, -1}},      // C
      {4, {-1, 0, 0}, {-1, 0, 0}},     // Ls
      {5, {1, 0, 0}, {1, 0, 0}},       // Rs
      {6, {-1, 1, 1}, {-1, 1, -1}},    // Tfl
      {7, {1, 1, 1}, {1, 1, -1}},      // Tfr
      {10, {-1, -1, 1}, {-1, 1, 1}},   // Tbl
      {11, {1, -1, 1}, {1, 1, 1}},     // Tbr
      {14, {-1, -1, 0}, {-1, 0, 1}},   // Lb
      {15, {1, -1, 0}, {1, 0, 1}},     // Rb
      {16, {0, -1, 0}, {0, 0, 1}},     // Cb
  };
  for (const auto &entry : table) {
    auto adm = SpatialMixer::fixedPosition(entry.label);
    assert(adm == entry.adm);
    assert(adm[0] != 0 || adm[1] != 0 || adm[2] != 0);
    auto win = SpatialMixer::windowsPosition(adm);
    assert(win == entry.win);
  }
  assert((SpatialMixer::fixedPosition(3) == std::array<double, 3>{0, 0, 0}));
  assert((SpatialMixer::fixedPosition(23) == std::array<double, 3>{0, 0, 0}));

  // Verify dynamic fallback renders every primary bed at its Windows Spatial
  // Audio position even when gain-only bed events (flags == 0) are applied.
  constexpr uint32_t chCount = 12, samples = 40;
  std::vector<int32_t> pcm(size_t(chCount) * samples, 4194304);
  std::vector<uint8_t> labels(chCount);
  std::vector<NspEvent> evs;
  for (uint32_t ch = 0; ch < chCount; ch++) {
    labels[ch] = table[ch].label;
    NspEvent e{};
    e.id = NSP_BED_EVENT_ID_FLAG | ch;
    e.flags = 0;
    e.sample_pos = 0;
    e.gain_db = -6.f;
    e.ramp = 20;
    evs.push_back(e);
  }
  Frame frame{};
  frame.start = 0;
  frame.view = {pcm.data(), labels.data(), nullptr, evs.data(), 0, 48000,
                samples,    chCount,       0,       chCount,    0};
  std::vector<Frame> frames{frame};

  fallbackBeds = true;
  auto mix = std::make_unique<SpatialMixer>();
  Buffers buffers;
  size_t index = 0;
  std::vector<uint32_t> eventCursors(1, 0);
  uint64_t nonzero = 0;
  uint64_t before = allocations.load();
  optimizedCycle(*mix, buffers, frames, index, eventCursors, 0, samples,
                 nonzero);
  assert(allocations.load() == before);
  assert(mix->slotCount == chCount);
  for (uint32_t ch = 0; ch < chCount; ch++) {
    auto &s = mix->slots[ch];
    assert(s.dynamic && s.positioned);
    assert(s.position == table[ch].win);
  }
  fallbackBeds = false;
  puts("{\"primaryBedFallbackCoordinatesPassed\":true}");
}
static void bedGainAndMuteSentinelTest() {
  constexpr uint32_t chCount = 4, samples = 40;
  Synthetic data(chCount, samples, false, false);
  for (size_t f = 0; f < data.frames.size(); f++) {
    uint8_t labels[] = {0, 1, 6, 7};
    for (uint32_t ch = 0; ch < chCount; ch++)
      data.labels[f][ch] = labels[ch];
    data.objects[f].clear();
    data.events[f].clear();
    uint64_t at = data.frames[f].start;
    // Ramp ch 0 smoothly, mute ch 1 with -128 dB sentinel on frame 2, unmute
    // on frame 4.
    NspEvent e0{};
    e0.id = NSP_BED_EVENT_ID_FLAG | 0;
    e0.flags = 0;
    e0.sample_pos = at;
    e0.gain_db = -float((f % 5) * 3);
    e0.ramp = samples;
    data.events[f].push_back(e0);

    NspEvent e1{};
    e1.id = NSP_BED_EVENT_ID_FLAG | 1;
    e1.flags = 0;
    e1.sample_pos = at;
    e1.gain_db = (f == 2 || f == 3) ? -128.f : 0.f;
    e1.ramp = (f == 2) ? 0u : 20u;
    data.events[f].push_back(e1);

    data.frames[f].view.object_count = 0;
    data.frames[f].view.events = data.events[f].data();
    data.frames[f].view.event_count = uint32_t(data.events[f].size());
  }
  differential(data.frames, 64, "bed-gain-ramp-and-mute-static");
  fallbackBeds = true;
  differential(data.frames, 64, "bed-gain-ramp-and-mute-fallback");
  fallbackBeds = false;

  // Verify exact 0.0f output on -128 dB mute sentinel with zero ramp.
  std::vector<int32_t> pcm(samples, 8388607);
  uint8_t label = 0;
  NspEvent mute{};
  mute.id = NSP_BED_EVENT_ID_FLAG | 0;
  mute.flags = 0;
  mute.sample_pos = 0;
  mute.gain_db = -128.f;
  mute.ramp = 0;
  Frame frame{};
  frame.start = 0;
  frame.view = {pcm.data(), &label, nullptr, &mute, 0, 48000, samples, 1,
                0,          1,      0};
  std::vector<Frame> single{frame};
  auto mix = std::make_unique<SpatialMixer>();
  Buffers buffers;
  size_t index = 0;
  std::vector<uint32_t> evs(1, 0);
  uint64_t nonzero = 0;
  uint64_t before = allocations.load();
  optimizedCycle(*mix, buffers, single, index, evs, 0, samples, nonzero);
  assert(allocations.load() == before);
  assert(nonzero == 0);
  for (uint32_t i = 0; i < samples; i++)
    assert(mix->slots[0].buffer[i] == 0.f);
  puts("{\"bedMuteSentinelExactZeroPassed\":true}");
}
static void dualLfeHeadroomTest() {
  constexpr uint32_t samples = 40;
  // Positive and negative full scale on both LFE (3) and LFE2 (23).
  std::vector<int32_t> pcm(size_t(2) * samples);
  for (uint32_t i = 0; i < samples; i++) {
    int32_t v = (i % 2 == 0) ? 8388608 : -8388608;
    pcm[size_t(i) * 2 + 0] = v;
    pcm[size_t(i) * 2 + 1] = v;
  }
  uint8_t labels[2] = {3, 23};
  Frame frame{};
  frame.start = 0;
  frame.view = {pcm.data(), labels, nullptr, nullptr, 0, 48000, samples, 2,
                0,          0,      0};
  std::vector<Frame> frames{frame};
  auto mix = std::make_unique<SpatialMixer>();
  Buffers buffers;
  size_t index = 0;
  std::vector<uint32_t> evs(1, 0);
  uint64_t nonzero = 0;
  uint64_t before = allocations.load();
  optimizedCycle(*mix, buffers, frames, index, evs, 0, samples, nonzero);
  assert(allocations.load() == before);
  assert(mix->slotCount == 1);
  for (uint32_t i = 0; i < samples; i++) {
    float out = mix->slots[0].buffer[i];
    assert(out >= -1.f && out <= 1.f);
    assert(out == ((i % 2 == 0) ? 1.f : -1.f));
  }
  puts("{\"dualLfeHeadroomPassed\":true}");
}
static void drcGainRampingTest() {
  Synthetic data(6, 40, false, false);
  for (size_t f = 0; f < data.frames.size(); f++) {
    data.frames[f].loudness.drc_gain = (f % 2 == 0) ? 0.5f : 0.85f;
    data.frames[f].loudness.drc_ramp_duration = 20;
    data.frames[f].loudness.dialogue_level = -27;
  }
  differential(data.frames, 64, "drc-disabled", false);
  differential(data.frames, 64, "drc-enabled", true);
}
static void drcConfigResolutionTest() {
  // Default / disabled: applyDrc=0 and omitted drcMode stays Off.
  assert(resolveDrcMode(false, L"") == NSP_DRC_MODE_OFF);
  assert(!isDrcEnabled(resolveDrcMode(false, L"")));
  assert(resolveDrcMode(false, static_cast<const wchar_t *>(nullptr)) ==
         NSP_DRC_MODE_OFF);

  // Backward compatibility: applyDrc=1 with omitted drcMode maps to Standard.
  assert(resolveDrcMode(true, L"") == NSP_DRC_MODE_STANDARD);
  assert(isDrcEnabled(resolveDrcMode(true, L"")));
  assert(resolveDrcMode(true, L"   ") == NSP_DRC_MODE_STANDARD);

  // Explicit drcMode values (case-insensitive and whitespace-trimmed).
  assert(resolveDrcMode(false, L"standard") == NSP_DRC_MODE_STANDARD);
  assert(resolveDrcMode(false, L" Standard ") == NSP_DRC_MODE_STANDARD);
  assert(isDrcEnabled(resolveDrcMode(false, L"standard")));

  assert(resolveDrcMode(false, L"heavy") == NSP_DRC_MODE_HEAVY);
  assert(resolveDrcMode(false, L"\tHEAVY\r\n") == NSP_DRC_MODE_HEAVY);
  assert(isDrcEnabled(resolveDrcMode(false, L"heavy")));

  assert(resolveDrcMode(true, L"off") == NSP_DRC_MODE_OFF);
  assert(resolveDrcMode(true, L" OFF ") == NSP_DRC_MODE_OFF);
  assert(!isDrcEnabled(resolveDrcMode(true, L"off")));

  // Narrow-string overload and unknown-value fallback.
  assert(resolveDrcMode(false, "heavy") == NSP_DRC_MODE_HEAVY);
  assert(resolveDrcMode(true, "unknown") == NSP_DRC_MODE_STANDARD);
  assert(resolveDrcMode(false, "unknown") == NSP_DRC_MODE_OFF);

  puts("{\"case\":\"drc-config-resolution\",\"passed\":true}");
}
static void benchmark() {
  using clock = std::chrono::steady_clock;
  for (uint32_t channels : {16u, 32u, 128u}) {
    Synthetic source(channels, 1536, false, false);
    auto &frames = source.frames;
    constexpr uint32_t n = 480;
    uint64_t oldNs = 0, newNs = 0;
    for (int repeat = 0; repeat < 4; repeat++) {
      Reference ref;
      size_t index = 0;
      std::vector<uint32_t> events(frames.size());
      auto begin = clock::now();
      for (int64_t at = 0; at < 1536 * 17; at += n)
        ref.cycle(frames, index, events, at, n);
      auto elapsed = clock::now() - begin;
      if (repeat)
        oldNs += std::chrono::duration_cast<std::chrono::nanoseconds>(elapsed)
                     .count();
      auto mix = std::make_unique<SpatialMixer>();
      Buffers buffers;
      index = 0;
      events.assign(frames.size(), 0);
      uint64_t nonzero = 0;
      begin = clock::now();
      for (int64_t at = 0; at < 1536 * 17; at += n)
        optimizedCycle(*mix, buffers, frames, index, events, at, n, nonzero);
      elapsed = clock::now() - begin;
      if (repeat)
        newNs += std::chrono::duration_cast<std::chrono::nanoseconds>(elapsed)
                     .count();
      assert(nonzero == ref.nonzero);
    }
    printf("{\"benchmarkSignals\":%u,\"referenceMs\":%.6f,\"optimizedMs\":%.6f,"
           "\"kernelSpeedup\":%.3f,\"syntheticKernelOnly\":true}\n",
           channels, oldNs / 3e6, newNs / 3e6, double(oldNs) / newNs);
  }
}
static void churnTest() {
  auto mix = std::make_unique<SpatialMixer>();
  Buffers buffers;
  constexpr uint32_t period = 480;
  std::vector<int32_t> pcm(period, 100000);
  uint8_t label = 24;
  uint64_t retiredSlots = 0, nonzero = 0;
  auto prepareBuffer = [&](SpatialMixer::Slot &s) {
    s.buffer = buffers.data.data() + size_t(&s - mix->slots.data()) * 4096;
    memset(s.buffer, 0, period * 4);
  };
  auto noFuture = [](size_t, NspFrame &) { return false; };
  uint64_t before = allocations.load();
  for (uint32_t id = 1; id <= 1000; id++) {
    uint64_t start = uint64_t(id - 1) * period;
    NspObject obj{id, 0};
    NspEvent ev{};
    ev.id = id;
    ev.flags = 1;
    ev.sample_pos = start;
    ev.pos[0] = (id % 3) ? 0.5 : -0.5;
    ev.pos[1] = 1.0;
    ev.pos[2] = 0.25;
    ev.gain_db = 0.f;
    ev.ramp = 0;
    NspFrame f{pcm.data(), &label, &obj, &ev, 0, 48000, period, 1, 1, 1, 0};
    mix->beginCycle();
    for (uint32_t i = 0; i < mix->slotCount; i++)
      if (mix->slots[i].inUse)
        prepareBuffer(mix->slots[i]);
    auto resolve = [&](uint8_t lbl, uint32_t objId) -> SpatialMixer::Slot * {
      auto *s = mix->slot(key(lbl, objId), true, lbl);
      if (s && !s->buffer)
        prepareBuffer(*s);
      return s;
    };
    assert(mix->prepare(f, start, noFuture, resolve, fixed));
    uint32_t event = 0;
    assert(mix->render(f, start, event, 0, period, 0, nonzero));
    mix->finishCycle();
    retiredSlots += mix->retireInactive([](SpatialMixer::Slot &s) {
      s.native = nullptr;
    });
    assert(mix->activeSlotCount() <= 2);
    assert(mix->activePoseCount() <= SpatialMixer::maxPoses);
  }
  assert(allocations.load() == before);
  assert(retiredSlots == 999);
  assert(mix->activeSlotCount() == 1);
  // Multi-frame in one cycle: frame A renders object 2001 and frame B switches
  // to object 2002 in the same cycle. Object 2001 stays alive for the cycle
  // and retires on the next cycle.
  auto multiMix = std::make_unique<SpatialMixer>();
  uint64_t multiRetired = 0;
  auto multiPrepare = [&](SpatialMixer::Slot &s) {
    s.buffer = buffers.data.data() + size_t(&s - multiMix->slots.data()) * 4096;
    memset(s.buffer, 0, period * 4);
    if (!s.native)
      s.native = reinterpret_cast<void *>(uintptr_t(s.key));
  };
  auto multiResolve = [&](uint8_t lbl, uint32_t objId) -> SpatialMixer::Slot * {
    auto *s = multiMix->slot(key(lbl, objId), true, lbl);
    if (s && !s->buffer)
      multiPrepare(*s);
    return s;
  };
  NspObject objA{2001, 0}, objB{2002, 0};
  NspFrame frameA{pcm.data(), &label, &objA, nullptr, 0, 48000,
                  240,        1,      1,     0,       0};
  NspFrame frameB{pcm.data(), &label, &objB, nullptr, 0, 48000,
                  240,        1,      1,     0,       0};
  before = allocations.load();
  multiMix->beginCycle();
  assert(multiMix->prepare(frameA, 0, noFuture, multiResolve, fixed));
  uint32_t evA = 0, evB = 0;
  assert(multiMix->render(frameA, 0, evA, 0, 240, 0, nonzero));
  assert(multiMix->prepare(frameB, 240, noFuture, multiResolve, fixed));
  assert(multiMix->render(frameB, 240, evB, 0, 240, 240, nonzero));
  multiMix->finishCycle();
  multiRetired += multiMix->retireInactive([](SpatialMixer::Slot &s) {
    assert(s.native != nullptr);
    s.native = nullptr;
  });
  assert(multiRetired == 0 && multiMix->activeSlotCount() == 2);
  multiMix->beginCycle();
  for (uint32_t i = 0; i < multiMix->slotCount; i++)
    if (multiMix->slots[i].inUse)
      multiPrepare(multiMix->slots[i]);
  assert(multiMix->prepare(frameB, 240, noFuture, multiResolve, fixed));
  assert(multiMix->render(frameB, 240, evB, 0, 240, 0, nonzero));
  multiMix->finishCycle();
  multiRetired += multiMix->retireInactive([](SpatialMixer::Slot &s) {
    assert(s.native != nullptr);
    s.native = nullptr;
  });
  assert(multiRetired == 1 && multiMix->activeSlotCount() == 1);
  assert(allocations.load() == before);
  puts("{\"case\":\"dynamic-object-churn-1000\",\"retiredSlots\":999,"
       "\"kernelHeapAllocations\":0,\"passed\":true}");
}
static void prepareAtomicityTest() {
  auto mix = std::make_unique<SpatialMixer>();
  Buffers buffers;
  auto prepareBuffer = [&](SpatialMixer::Slot &s) {
    s.buffer = buffers.data.data() + size_t(&s - mix->slots.data()) * 4096;
    memset(s.buffer, 0, 480 * 4);
  };
  auto noFuture = [](size_t, NspFrame &) { return false; };
  uint8_t baseLabels[2]{0, 24};
  NspObject baseObj[1]{{42, 1}};
  std::vector<int32_t> pcm(480 * 3, 0);
  NspFrame baseFrame{pcm.data(), baseLabels, baseObj, nullptr, 0, 48000,
                     480,        2,          1,       0,       0};
  mix->beginCycle();
  auto baseResolve = [&](uint8_t lbl, uint32_t id) -> SpatialMixer::Slot * {
    auto *s = mix->slot(key(lbl, id), lbl == 24, lbl);
    if (s && !s->buffer)
      prepareBuffer(*s);
    return s;
  };
  assert(mix->prepare(baseFrame, 100, noFuture, baseResolve, fixed));
  const uint32_t savedChannels = mix->channels;
  const auto savedLabels = mix->knownLabels;
  const auto savedIds = mix->knownIds;
  const auto savedRoutes = mix->routes;
  const uint64_t savedMappedStart = mix->mappedStart;
  const uint64_t savedRouteBuilds = mix->routeBuilds;
  const uint32_t savedActiveSlots = mix->activeSlotCount();
  const uint32_t savedActivePoses = mix->activePoseCount();
  // Case 1: channel 2 of a 3-channel frame is an object with missing ID.
  uint8_t missingIdLabels[3]{1, 24, 24};
  NspObject missingIdObjs[1]{{77, 1}};
  NspFrame missingIdFrame{pcm.data(), missingIdLabels, missingIdObjs, nullptr,
                          0,          48000,           480,           3,
                          1,          0,               0};
  uint32_t cleaned = 0;
  uint64_t before = allocations.load();
  assert(!mix->prepare(missingIdFrame, 200, noFuture, baseResolve, fixed,
                       [&](SpatialMixer::Slot &) { cleaned++; }));
  assert(allocations.load() == before);
  assert(cleaned == 2);
  assert(mix->channels == savedChannels);
  assert(mix->knownLabels == savedLabels);
  assert(mix->knownIds == savedIds);
  assert(mix->mappedStart == savedMappedStart);
  assert(mix->routeBuilds == savedRouteBuilds);
  assert(mix->activeSlotCount() == savedActiveSlots);
  assert(mix->activePoseCount() == savedActivePoses);
  for (uint32_t ch = 0; ch < savedChannels; ch++) {
    assert(mix->routes[ch].slot == savedRoutes[ch].slot);
    assert(mix->routes[ch].pose == savedRoutes[ch].pose);
  }
  // Case 2: resolve() returns nullptr on channel 2 of a 3-channel frame.
  uint8_t failResolveLabels[3]{2, 24, 24};
  NspObject failResolveObjs[2]{{88, 1}, {99, 2}};
  NspFrame failResolveFrame{pcm.data(), failResolveLabels, failResolveObjs,
                            nullptr,    0,                 48000,
                            480,        3,                 2,
                            0,          0};
  cleaned = 0;
  auto failingResolve = [&](uint8_t lbl, uint32_t id) -> SpatialMixer::Slot * {
    if (id == 99)
      return nullptr;
    return baseResolve(lbl, id);
  };
  before = allocations.load();
  assert(!mix->prepare(failResolveFrame, 300, noFuture, failingResolve, fixed,
                       [&](SpatialMixer::Slot &) { cleaned++; }));
  assert(allocations.load() == before);
  assert(cleaned == 2);
  assert(mix->channels == savedChannels);
  assert(mix->knownLabels == savedLabels);
  assert(mix->knownIds == savedIds);
  assert(mix->mappedStart == savedMappedStart);
  assert(mix->routeBuilds == savedRouteBuilds);
  assert(mix->activeSlotCount() == savedActiveSlots);
  assert(mix->activePoseCount() == savedActivePoses);
  for (uint32_t ch = 0; ch < savedChannels; ch++) {
    assert(mix->routes[ch].slot == savedRoutes[ch].slot);
    assert(mix->routes[ch].pose == savedRoutes[ch].pose);
  }
  puts("{\"case\":\"prepare-atomicity-rollback\",\"kernelHeapAllocations\":0,"
       "\"passed\":true}");
}
static void bedPoseEvictionAndAliasingTest() {
  constexpr uint32_t period = 64;
  auto noFuture = [](size_t, NspFrame &) { return false; };
  std::vector<int32_t> pcm1(period, 8388608);
  std::vector<int32_t> pcm2(period * 2, 8388608);
  std::vector<NspEvent> fillEvents(SpatialMixer::maxPoses);
  // Case 1: prepare() cannot alias a muted bed channel when all 512 pose
  // entries are full and the bed pose is not in the previous routes[].
  {
    auto mix = std::make_unique<SpatialMixer>();
    Buffers buffers;
    auto prepareBuffer = [&](SpatialMixer::Slot &s) {
      s.buffer = buffers.data.data() + size_t(&s - mix->slots.data()) * 4096;
      memset(s.buffer, 0, period * 4);
    };
    auto resolve = [&](uint8_t lbl, uint32_t id) -> SpatialMixer::Slot * {
      auto *s = mix->slot(key(lbl, id), lbl == 24, lbl);
      if (s && !s->buffer)
        prepareBuffer(*s);
      return s;
    };
    const uint32_t bedPoseId = NSP_BED_EVENT_ID_FLAG | 0u;
    // Cycle 1: establish muted bed channel 0 (lastActiveCycle == 1).
    uint8_t bedLabel = 0;
    NspEvent muteBed{};
    muteBed.id = bedPoseId;
    muteBed.sample_pos = 0;
    muteBed.gain_db = -128.f;
    NspFrame f1{pcm1.data(), &bedLabel, nullptr, &muteBed, 0, 48000,
                period,      1,         0,       1,        0};
    mix->beginCycle();
    assert(mix->prepare(f1, 0, noFuture, resolve, fixed));
    uint32_t ev = 0;
    uint64_t nonzero = 0;
    assert(mix->render(f1, 0, ev, 0, period, 0, nonzero));
    mix->finishCycle();
    assert(nonzero == 0);
    // Cycle 2: switch layout away from bed 0 and fill all 511 remaining pose
    // entries so bed 0 has the oldest lastActiveCycle (1) and is not routed.
    uint8_t objLabel = 24;
    NspObject fillerObj{1000, 0};
    for (uint32_t i = 0; i < SpatialMixer::maxPoses - 1; i++) {
      fillEvents[i] = NspEvent{};
      fillEvents[i].id = 1000u + i;
      fillEvents[i].sample_pos = period;
      fillEvents[i].gain_db = 0.f;
    }
    NspFrame f2{pcm1.data(),
                &objLabel,
                &fillerObj,
                fillEvents.data(),
                0,
                48000,
                period,
                1,
                1,
                SpatialMixer::maxPoses - 1,
                0};
    mix->beginCycle();
    for (uint32_t i = 0; i < mix->slotCount; i++)
      if (mix->slots[i].inUse)
        prepareBuffer(mix->slots[i]);
    assert(mix->prepare(f2, period, noFuture, resolve, fixed));
    ev = 0;
    assert(mix->render(f2, period, ev, 0, period, 0, nonzero));
    mix->finishCycle();
    assert(mix->activePoseCount() == SpatialMixer::maxPoses);
    // Cycle 3: prepare() layout with muted bed 0 + brand-new object 0x270f.
    uint8_t mixedLabels[2]{0, 24};
    NspObject newObj{0x270fu, 1};
    NspFrame f3{pcm2.data(), mixedLabels, &newObj, nullptr, 0, 48000,
                period,      2,           1,       0,       0};
    uint64_t before = allocations.load();
    mix->beginCycle();
    for (uint32_t i = 0; i < mix->slotCount; i++)
      if (mix->slots[i].inUse)
        prepareBuffer(mix->slots[i]);
    assert(mix->prepare(f3, period * 2, noFuture, resolve, fixed));
    assert(mix->routes[0].pose != nullptr);
    assert(mix->routes[1].pose != nullptr);
    assert(mix->routes[0].pose != mix->routes[1].pose);
    assert(mix->routes[0].pose->id == bedPoseId);
    assert(mix->routes[0].pose->value.gain == 0.0);
    assert(mix->routes[1].pose->id == 0x270fu);
    ev = 0;
    nonzero = 0;
    assert(mix->render(f3, period * 2, ev, 0, period, 0, nonzero));
    mix->finishCycle();
    assert(allocations.load() == before);
    for (uint32_t i = 0; i < period; i++) {
      assert(mix->routes[0].slot->buffer[i] == 0.f);
      assert(mix->routes[1].slot->buffer[i] > 0.5f);
    }
  }
  // Case 1b: reversed order — preparing a new pose on ch0 before an existing
  // unrouted muted bed pose on ch1 must reserve ch1's pose before evicting.
  {
    auto mix = std::make_unique<SpatialMixer>();
    Buffers buffers;
    auto prepareBuffer = [&](SpatialMixer::Slot &s) {
      s.buffer = buffers.data.data() + size_t(&s - mix->slots.data()) * 4096;
      memset(s.buffer, 0, period * 4);
    };
    auto resolve = [&](uint8_t lbl, uint32_t id) -> SpatialMixer::Slot * {
      auto *s = mix->slot(key(lbl, id), lbl == 24, lbl);
      if (s && !s->buffer)
        prepareBuffer(*s);
      return s;
    };
    const uint32_t bed0Id = NSP_BED_EVENT_ID_FLAG | 0u;
    const uint32_t bed1Id = NSP_BED_EVENT_ID_FLAG | 1u;
    // Cycle 1: labels {24, 1}, object ID 1000 on ch0 and -128 dB bed mute on
    // ch1 (lastActiveCycle == 1).
    uint8_t cycle1Labels[2]{24, 1};
    NspObject obj1000{1000u, 0};
    NspEvent muteBed1{};
    muteBed1.id = bed1Id;
    muteBed1.sample_pos = 0;
    muteBed1.gain_db = -128.f;
    NspFrame f1{pcm2.data(), cycle1Labels, &obj1000, &muteBed1, 0, 48000,
                period,      2,            1,        1,         0};
    mix->beginCycle();
    assert(mix->prepare(f1, 0, noFuture, resolve, fixed));
    uint32_t ev = 0;
    uint64_t nonzero = 0;
    assert(mix->render(f1, 0, ev, 0, period, 0, nonzero));
    mix->finishCycle();
    for (uint32_t i = 0; i < period; i++)
      assert(mix->routes[1].slot->buffer[i] == 0.f);
    // Cycle 2: route object 1000 alone, applying IDs 1000..1510 to fill all
    // 512 poses so unrouted muted bed 1 has the oldest lastActiveCycle (1).
    uint8_t objLabel = 24;
    for (uint32_t i = 0; i < SpatialMixer::maxPoses - 1; i++) {
      fillEvents[i] = NspEvent{};
      fillEvents[i].id = 1000u + i;
      fillEvents[i].sample_pos = period;
      fillEvents[i].gain_db = 0.f;
    }
    NspFrame f2{pcm1.data(),
                &objLabel,
                &obj1000,
                fillEvents.data(),
                0,
                48000,
                period,
                1,
                1,
                SpatialMixer::maxPoses - 1,
                0};
    mix->beginCycle();
    for (uint32_t i = 0; i < mix->slotCount; i++)
      if (mix->slots[i].inUse)
        prepareBuffer(mix->slots[i]);
    assert(mix->prepare(f2, period, noFuture, resolve, fixed));
    ev = 0;
    assert(mix->render(f2, period, ev, 0, period, 0, nonzero));
    mix->finishCycle();
    assert(mix->activePoseCount() == SpatialMixer::maxPoses);
    // Cycle 3: prepare two beds {0, 1} with no new events. Bed 0 on ch0 must
    // not evict muted bed 1 on ch1.
    uint8_t twoBeds[2]{0, 1};
    NspFrame f3{pcm2.data(), twoBeds, nullptr, nullptr, 0, 48000,
                period,      2,       0,       0,       0};
    uint64_t before = allocations.load();
    mix->beginCycle();
    for (uint32_t i = 0; i < mix->slotCount; i++)
      if (mix->slots[i].inUse)
        prepareBuffer(mix->slots[i]);
    assert(mix->prepare(f3, period * 2, noFuture, resolve, fixed));
    assert(mix->routes[0].pose != nullptr);
    assert(mix->routes[1].pose != nullptr);
    assert(mix->routes[0].pose != mix->routes[1].pose);
    assert(mix->routes[0].pose->id == bed0Id);
    assert(mix->routes[0].pose->value.gain == 1.0);
    assert(mix->routes[1].pose->id == bed1Id);
    assert(mix->routes[1].pose->value.gain == 0.0);
    ev = 0;
    nonzero = 0;
    assert(mix->render(f3, period * 2, ev, 0, period, 0, nonzero));
    mix->finishCycle();
    assert(allocations.load() == before);
    for (uint32_t i = 0; i < period; i++) {
      assert(mix->routes[0].slot->buffer[i] > 0.5f);
      assert(mix->routes[1].slot->buffer[i] == 0.f);
    }
  }
  // Case 2: apply() cannot evict a routed bed pose before render() refreshes
  // its lastActiveCycle when all 512 pose entries are full.
  {
    auto mix = std::make_unique<SpatialMixer>();
    Buffers buffers;
    auto prepareBuffer = [&](SpatialMixer::Slot &s) {
      s.buffer = buffers.data.data() + size_t(&s - mix->slots.data()) * 4096;
      memset(s.buffer, 0, period * 4);
    };
    auto resolve = [&](uint8_t lbl, uint32_t id) -> SpatialMixer::Slot * {
      auto *s = mix->slot(key(lbl, id), lbl == 24, lbl);
      if (s && !s->buffer)
        prepareBuffer(*s);
      return s;
    };
    const uint32_t bedPoseId = NSP_BED_EVENT_ID_FLAG | 0u;
    uint8_t bedLabel = 0;
    NspEvent muteBed{};
    muteBed.id = bedPoseId;
    muteBed.sample_pos = 0;
    muteBed.gain_db = -128.f;
    NspFrame f1{pcm1.data(), &bedLabel, nullptr, &muteBed, 0, 48000,
                period,      1,         0,       1,        0};
    mix->beginCycle();
    assert(mix->prepare(f1, 0, noFuture, resolve, fixed));
    uint32_t ev = 0;
    uint64_t nonzero = 0;
    assert(mix->render(f1, 0, ev, 0, period, 0, nonzero));
    mix->finishCycle();
    // Cycle 2: fill the other 511 pose entries via apply() without rendering
    // bed 0, leaving routes[0].pose as the oldest entry (lastActiveCycle == 1).
    for (uint32_t i = 0; i < SpatialMixer::maxPoses - 1; i++) {
      fillEvents[i] = NspEvent{};
      fillEvents[i].id = 2000u + i;
      fillEvents[i].sample_pos = period;
      fillEvents[i].gain_db = 0.f;
    }
    NspFrame fillFrame{pcm1.data(),
                       &bedLabel,
                       nullptr,
                       fillEvents.data(),
                       0,
                       48000,
                       period,
                       1,
                       0,
                       SpatialMixer::maxPoses - 1,
                       0};
    mix->beginCycle();
    ev = 0;
    assert(mix->apply(fillFrame, ev, period));
    mix->finishCycle();
    assert(mix->activePoseCount() == SpatialMixer::maxPoses);
    // Cycle 3: render() runs apply() for new object 0x1e61 before the channel
    // loop refreshes routes[0].pose->lastActiveCycle.
    NspEvent newObjEvent{};
    newObjEvent.id = 0x1e61u;
    newObjEvent.sample_pos = period * 2;
    newObjEvent.gain_db = 0.f;
    NspFrame f3{pcm1.data(), &bedLabel, nullptr, &newObjEvent, 0, 48000,
                period,      1,         0,       1,            0};
    uint64_t before = allocations.load();
    mix->beginCycle();
    for (uint32_t i = 0; i < mix->slotCount; i++)
      if (mix->slots[i].inUse)
        prepareBuffer(mix->slots[i]);
    assert(mix->prepare(f3, period * 2, noFuture, resolve, fixed));
    ev = 0;
    nonzero = 0;
    assert(mix->render(f3, period * 2, ev, 0, period, 0, nonzero));
    mix->finishCycle();
    assert(allocations.load() == before);
    assert(mix->routes[0].pose->id == bedPoseId);
    assert(mix->routes[0].pose->value.gain == 0.0);
    assert(nonzero == 0);
    for (uint32_t i = 0; i < period; i++)
      assert(mix->routes[0].slot->buffer[i] == 0.f);
  }
  // Case 3: failed prepare() rolls back touched lastActiveCycle values.
  {
    auto mix = std::make_unique<SpatialMixer>();
    Buffers buffers;
    auto prepareBuffer = [&](SpatialMixer::Slot &s) {
      s.buffer = buffers.data.data() + size_t(&s - mix->slots.data()) * 4096;
      memset(s.buffer, 0, period * 4);
    };
    auto resolve = [&](uint8_t lbl, uint32_t id) -> SpatialMixer::Slot * {
      auto *s = mix->slot(key(lbl, id), lbl == 24, lbl);
      if (s && !s->buffer)
        prepareBuffer(*s);
      return s;
    };
    const uint32_t bedPoseId = NSP_BED_EVENT_ID_FLAG | 0u;
    uint8_t bedLabel = 0;
    NspFrame f1{pcm1.data(), &bedLabel, nullptr, nullptr, 0, 48000,
                period,      1,         0,       0,       0};
    mix->beginCycle();
    assert(mix->prepare(f1, 0, noFuture, resolve, fixed));
    mix->finishCycle();
    auto *bedPose = mix->findPose(bedPoseId);
    assert(bedPose != nullptr);
    const uint64_t priorCycle = bedPose->lastActiveCycle;
    assert(priorCycle == 1);
    mix->beginCycle();
    assert(mix->cycleIndex == 2);
    uint8_t badLabels[2]{0, 24};
    NspFrame badFrame{pcm2.data(), badLabels, nullptr, nullptr, 0, 48000,
                      period,      2,         0,       0,       0};
    uint64_t before = allocations.load();
    assert(!mix->prepare(badFrame, period, noFuture, resolve, fixed));
    assert(allocations.load() == before);
    assert(bedPose->lastActiveCycle == priorCycle);
    // Also verify Pass 2 allocation failure rolls back Pass 1 reservations and
    // newly allocated slots: fill the remaining 511 poses in cycle 2 so only
    // bed ch0 has lastActiveCycle == 1, then prepare {1, 0} where Pass 1
    // reserves existing bed ch0 (leaving 0 evictable poses) and Pass 2 fails
    // to allocate missing bed ch1.
    for (uint32_t i = 0; i < SpatialMixer::maxPoses - 1; i++) {
      fillEvents[i] = NspEvent{};
      fillEvents[i].id = 4000u + i;
      fillEvents[i].sample_pos = period;
      fillEvents[i].gain_db = 0.f;
    }
    NspFrame fill2{pcm1.data(),
                   &bedLabel,
                   nullptr,
                   fillEvents.data(),
                   0,
                   48000,
                   period,
                   1,
                   0,
                   SpatialMixer::maxPoses - 1,
                   0};
    uint32_t ev = 0;
    assert(mix->apply(fill2, ev, period));
    assert(mix->activePoseCount() == SpatialMixer::maxPoses);
    const uint32_t slotsBeforePass2Fail = mix->activeSlotCount();
    uint8_t reversedBeds[2]{1, 0};
    NspFrame failPass2{pcm2.data(), reversedBeds, nullptr, nullptr, 0, 48000,
                       period,      2,            0,       0,       0};
    before = allocations.load();
    assert(!mix->prepare(failPass2, period * 2, noFuture, resolve, fixed));
    assert(allocations.load() == before);
    assert(bedPose->lastActiveCycle == priorCycle);
    assert(mix->activeSlotCount() == slotsBeforePass2Fail);
  }
  // Case 4: unused bed poses can be reclaimed after a layout change.
  {
    auto mix = std::make_unique<SpatialMixer>();
    Buffers buffers;
    auto prepareBuffer = [&](SpatialMixer::Slot &s) {
      s.buffer = buffers.data.data() + size_t(&s - mix->slots.data()) * 4096;
      memset(s.buffer, 0, period * 4);
    };
    auto resolve = [&](uint8_t lbl, uint32_t id) -> SpatialMixer::Slot * {
      auto *s = mix->slot(key(lbl, id), lbl == 24, lbl);
      if (s && !s->buffer)
        prepareBuffer(*s);
      return s;
    };
    const uint32_t bed0Id = NSP_BED_EVENT_ID_FLAG | 0u;
    const uint32_t bed1Id = NSP_BED_EVENT_ID_FLAG | 1u;
    uint8_t twoBeds[2]{0, 1};
    NspFrame f1{pcm2.data(), twoBeds, nullptr, nullptr, 0, 48000,
                period,      2,       0,       0,       0};
    mix->beginCycle();
    assert(mix->prepare(f1, 0, noFuture, resolve, fixed));
    mix->finishCycle();
    assert(mix->findPose(bed0Id) != nullptr);
    assert(mix->findPose(bed1Id) != nullptr);
    // Cycle 2: shrink layout to bed 0 only, then fill the remaining 510 poses
    // so unused bed 1 is the unique oldest pose (lastActiveCycle == 1).
    uint8_t oneBed = 0;
    for (uint32_t i = 0; i < SpatialMixer::maxPoses - 2; i++) {
      fillEvents[i] = NspEvent{};
      fillEvents[i].id = 3000u + i;
      fillEvents[i].sample_pos = period;
      fillEvents[i].gain_db = 0.f;
    }
    NspFrame f2{pcm1.data(),
                &oneBed,
                nullptr,
                fillEvents.data(),
                0,
                48000,
                period,
                1,
                0,
                SpatialMixer::maxPoses - 2,
                0};
    mix->beginCycle();
    for (uint32_t i = 0; i < mix->slotCount; i++)
      if (mix->slots[i].inUse)
        prepareBuffer(mix->slots[i]);
    assert(mix->prepare(f2, period, noFuture, resolve, fixed));
    uint32_t ev = 0;
    uint64_t nonzero = 0;
    assert(mix->render(f2, period, ev, 0, period, 0, nonzero));
    mix->finishCycle();
    assert(mix->activePoseCount() == SpatialMixer::maxPoses);
    // Cycle 3: allocating a new pose reclaims unused bed 1 while preserving
    // active bed 0.
    NspEvent reclaimEv{};
    reclaimEv.id = 0x3333u;
    reclaimEv.sample_pos = period * 2;
    reclaimEv.gain_db = 0.f;
    NspFrame f3{pcm1.data(), &oneBed, nullptr, &reclaimEv, 0, 48000,
                period,      1,       0,       1,          0};
    uint64_t before = allocations.load();
    mix->beginCycle();
    ev = 0;
    assert(mix->apply(f3, ev, period * 2));
    assert(allocations.load() == before);
    assert(mix->findPose(0x3333u) != nullptr);
    assert(mix->findPose(bed1Id) == nullptr);
    assert(mix->routes[0].pose != nullptr);
    assert(mix->routes[0].pose->id == bed0Id);
  }
  puts("{\"case\":\"bed-pose-eviction-and-aliasing\","
       "\"kernelHeapAllocations\":0,\"passed\":true}");
}
static void bedLabelTest() {
  for (uint32_t label = 0; label <= 29; label++) {
    uint8_t lbl = uint8_t(label);
    if (label == 24) {
      assert(!SpatialMixer::isKnownBedLabel(lbl));
#ifdef _WIN32
      assert(!SpatialSubmitter::isKnownBedLabel(lbl));
#endif
      continue;
    }
    assert(SpatialMixer::isKnownBedLabel(lbl));
    auto pos = SpatialMixer::fixedPosition(lbl);
#ifdef _WIN32
    assert(SpatialSubmitter::isKnownBedLabel(lbl));
    assert(SpatialSubmitter::fixedPosition(lbl) == pos);
#endif
    if (label == 3 || label == 23) {
      assert((pos == std::array<double, 3>{0.0, 0.0, 0.0}));
    } else {
      assert(pos[0] != 0.0 || pos[1] != 0.0 || pos[2] != 0.0);
    }
  }
  for (uint8_t invalid : {uint8_t(30), uint8_t(200), uint8_t(255)}) {
    assert(!SpatialMixer::isKnownBedLabel(invalid));
#ifdef _WIN32
    assert(!SpatialSubmitter::isKnownBedLabel(invalid));
#endif
  }
  auto mix = std::make_unique<SpatialMixer>();
  Buffers buffers;
  auto noFuture = [](size_t, NspFrame &) { return false; };
  std::vector<int32_t> pcm(480, 1000);
  for (uint8_t invalid : {uint8_t(30), uint8_t(200)}) {
    mix->beginCycle();
    bool resolved = false;
    auto resolve = [&](uint8_t lbl, uint32_t id) -> SpatialMixer::Slot * {
      if (lbl != 24 && !SpatialMixer::isKnownBedLabel(lbl))
        return nullptr;
      resolved = true;
      auto *s = mix->slot(key(lbl, id), true, lbl);
      if (s && !s->buffer)
        s->buffer = buffers.data.data();
      return s;
    };
    NspFrame f{pcm.data(), &invalid, nullptr, nullptr, 0, 48000,
               480,        1,        0,       0,       0};
    uint64_t before = allocations.load();
    assert(!mix->prepare(f, invalid, noFuture, resolve,
                         SpatialMixer::fixedPosition));
    assert(allocations.load() == before);
    assert(!resolved);
    assert(mix->activeSlotCount() == 0);
    assert(mix->channels == 0);
  }
  puts("{\"case\":\"bed-label-positions-and-rejection\","
       "\"kernelHeapAllocations\":0,\"passed\":true}");
}
static void truehdCrossFrameEvoOffsetRenderTest() {
  // Two 40-sample 48 kHz TrueHD AUs: [0, 40) and [40, 80).
  // With EVO offset = 8 and OAMD sample_offset = 40, the bed mute and paired
  // dynamic object gain event land at sample 48 (carried onto frame 1).
  constexpr uint32_t samples = 40, chCount = 2;
  std::vector<int32_t> pcm0(size_t(chCount) * samples, 4194304); // 0.5f
  std::vector<int32_t> pcm1(size_t(chCount) * samples, 4194304); // 0.5f
  uint8_t labels[chCount] = {0, 24};                             // L bed, object
  NspObject obj{10, 1};

  NspEvent bedMute{};
  bedMute.id = NSP_BED_EVENT_ID_FLAG | 0;
  bedMute.flags = 0;
  bedMute.sample_pos = 48;
  bedMute.gain_db = -128.f;
  bedMute.ramp = 0;

  NspEvent objGain{};
  objGain.id = 10;
  objGain.flags = 1;
  objGain.sample_pos = 48;
  objGain.pos[0] = 0.0;
  objGain.pos[1] = 1.0;
  objGain.pos[2] = 0.0;
  objGain.gain_db = -6.f;
  objGain.ramp = 0;

  NspEvent evs1[2] = {bedMute, objGain};

  Frame f0{};
  f0.start = 0;
  f0.view = {pcm0.data(), labels, &obj, nullptr, 0, 48000, samples, chCount,
             1,           0,      0};

  Frame f1{};
  f1.start = 40;
  f1.view = {pcm1.data(), labels, &obj, evs1, 0, 48000, samples, chCount,
             1,           2,      0};

  std::vector<Frame> frames{f0, f1};
  differential(frames, 40, "truehd-cross-frame-evo-offset-40");
  differential(frames, 80, "truehd-cross-frame-evo-offset-80");

  auto mix = std::make_unique<SpatialMixer>();
  Buffers buffers;
  size_t index = 0;
  std::vector<uint32_t> evCursors(2, 0);
  uint64_t nonzero = 0;
  uint64_t before = allocations.load();
  optimizedCycle(*mix, buffers, frames, index, evCursors, 0, 80, nonzero);
  assert(allocations.load() == before);
  assert(mix->slotCount == 2);

  const float *bedBuf = nullptr;
  const float *objBuf = nullptr;
  for (uint32_t i = 0; i < mix->slotCount; i++) {
    if (mix->slots[i].key == key(0, UINT32_MAX))
      bedBuf = mix->slots[i].buffer;
    else if (mix->slots[i].key == key(24, 10))
      objBuf = mix->slots[i].buffer;
  }
  assert(bedBuf && objBuf);

  const float expectedAtten = float(0.5 * pow(10., -6. / 20.));
  for (uint32_t i = 0; i < 80; i++) {
    if (i < 48) {
      assert(fabsf(bedBuf[i] - 0.5f) < 1e-6f);
      assert(fabsf(objBuf[i] - 0.5f) < 1e-6f);
    } else {
      assert(bedBuf[i] == 0.f);
      assert(fabsf(objBuf[i] - expectedAtten) < 1e-5f);
    }
  }
  puts("{\"truehdCrossFrameEvoOffsetRenderPassed\":true}");
}
static void objectToBedShrinkAndResumeTest() {
  auto mix = std::make_unique<SpatialMixer>();
  Buffers buffers;
  constexpr uint32_t samples = 40;
  auto prepareBuffer = [&](SpatialMixer::Slot &s) {
    s.buffer = buffers.data.data() + size_t(&s - mix->slots.data()) * 4096;
    memset(s.buffer, 0, samples * 4);
  };
  auto noFuture = [](size_t, NspFrame &) { return false; };
  auto resolve = [&](uint8_t lbl, uint32_t id) -> SpatialMixer::Slot * {
    auto *s = mix->slot(key(lbl, id), lbl == 24, lbl);
    if (s && !s->buffer)
      prepareBuffer(*s);
    return s;
  };

  std::vector<int32_t> pcm4(size_t(4) * samples, 4194304);
  std::vector<int32_t> pcm3(size_t(3) * samples, 4194304);
  uint8_t labels4[4]{0, 1, 2, 24};
  uint8_t labels3[3]{0, 1, 2};
  NspObject obj{10, 3};

  NspFrame frame0{pcm4.data(), labels4, &obj, nullptr, 0, 48000,
                  samples,     4,       1,    0,       0};
  NspFrame frame1Bed{pcm3.data(), labels3, nullptr, nullptr, 0, 48000,
                     samples,     3,       0,       0,       0};
  NspFrame frame2Resume{pcm4.data(), labels4, &obj, nullptr, 0, 48000,
                        samples,     4,       1,    0,       0};

  uint64_t nonzero = 0;
  uint64_t before = allocations.load();

  // Frame 0: 4-channel Atmos (L, R, C, Object id=10 at ch=3).
  mix->beginCycle();
  bool frame0PrepareOk = mix->prepare(frame0, 0, noFuture, resolve, fixed);
  assert(frame0PrepareOk);
  assert(mix->channels == 4);
  uint32_t ev0 = 0;
  assert(mix->render(frame0, 0, ev0, 0, samples, 0, nonzero));
  mix->finishCycle();
  assert(mix->retireInactive() == 0);
  assert(mix->activeSlotCount() == 4);

  // Frame 1: shrink to 3-channel bed-only PCM (L, R, C) with zero objects.
  mix->beginCycle();
  for (uint32_t i = 0; i < mix->slotCount; i++)
    if (mix->slots[i].inUse)
      prepareBuffer(mix->slots[i]);
  bool frame1PrepareOk =
      mix->prepare(frame1Bed, samples, noFuture, resolve, fixed);
  assert(frame1PrepareOk);
  assert(mix->channels == 3);
  uint32_t ev1 = 0;
  assert(mix->render(frame1Bed, samples, ev1, 0, samples, 0, nonzero));
  mix->finishCycle();
  assert(mix->retireInactive() == 1);
  assert(mix->activeSlotCount() == 3);

  // Negative check: stale out-of-range object channel on 3-channel bed frame
  // is rejected without mutating routes.
  NspFrame staleBed{pcm3.data(), labels3, &obj, nullptr, 0, 48000,
                    samples,     3,       1,    0,       0};
  assert(!mix->prepare(staleBed, samples * 2, noFuture, resolve, fixed));
  assert(mix->channels == 3);

  // Negative check: 4-channel object frame missing an object ID for label 24
  // is rejected without mutating routes.
  NspFrame missingObjId{pcm4.data(), labels4, nullptr, nullptr, 0, 48000,
                        samples,     4,       0,       0,       0};
  assert(!mix->prepare(missingObjId, samples * 2, noFuture, resolve, fixed));
  assert(mix->channels == 3);

  // Frame 2: resume 4-channel Atmos object layout.
  mix->beginCycle();
  for (uint32_t i = 0; i < mix->slotCount; i++)
    if (mix->slots[i].inUse)
      prepareBuffer(mix->slots[i]);
  bool frame2PrepareOk =
      mix->prepare(frame2Resume, samples * 2, noFuture, resolve, fixed);
  assert(frame2PrepareOk);
  assert(mix->channels == 4);
  uint32_t ev2 = 0;
  assert(mix->render(frame2Resume, samples * 2, ev2, 0, samples, 0, nonzero));
  mix->finishCycle();
  assert(mix->activeSlotCount() == 4);
  assert(allocations.load() == before);
  printf("{\"case\":\"object-to-bed-shrink-and-resume\",\"frame1_prepare_ok\":%"
         "d,\"kernelHeapAllocations\":0,\"passed\":true}\n",
         int(frame1PrepareOk));
}
static void sameWidthNewSegmentAndUnknownContinuationTest() {
  constexpr uint32_t samples = 40;
  std::vector<int32_t> pcm(size_t(2) * samples);
  for (uint32_t i = 0; i < samples; i++) {
    pcm[size_t(i) * 2 + 0] = 2097152; // 0.25f
    pcm[size_t(i) * 2 + 1] = 4194304; // 0.50f
  }
  uint8_t objLabels[2]{0, 24};
  uint8_t unknownLabels[2]{255, 255};
  uint8_t bedLabels[2]{0, 1};
  NspObject obj{10, 1};
  NspEvent muteObj{};
  muteObj.id = 10;
  muteObj.flags = 1;
  muteObj.sample_pos = 0;
  muteObj.pos[0] = 0.5;
  muteObj.pos[1] = 1.0;
  muteObj.pos[2] = 0.0;
  muteObj.gain_db = -128.f;
  muteObj.ramp = 0;

  NspFrame frame0Obj{pcm.data(), objLabels, &obj,    &muteObj, 0, 48000,
                     samples,    2,         1,       1,        0};
  NspFrame frame1SameSegUnknown{pcm.data(), unknownLabels, nullptr, nullptr,
                                0,          48000,         samples, 2,
                                0,          0,             0};
  NspFrame frame2NewSegUnknown{pcm.data(),
                               unknownLabels,
                               nullptr,
                               nullptr,
                               0,
                               48000,
                               samples,
                               2,
                               0,
                               0,
                               NSP_FRAME_FLAG_NEW_SEGMENT};
  NspFrame frame3BedDecl{pcm.data(), bedLabels, nullptr, nullptr, 0, 48000,
                         samples,    2,         0,       0,       0};

  auto mix = std::make_unique<SpatialMixer>();
  Buffers buffers;
  auto prepareBuffer = [&](SpatialMixer::Slot &s) {
    s.buffer = buffers.data.data() + size_t(&s - mix->slots.data()) * 4096;
    memset(s.buffer, 0, samples * 4);
  };
  auto resolve = [&](uint8_t lbl, uint32_t id) -> SpatialMixer::Slot * {
    auto *s = mix->slot(key(lbl, id), lbl == 24, lbl);
    if (s && !s->buffer)
      prepareBuffer(*s);
    return s;
  };
  auto noFuture = [](size_t, NspFrame &) { return false; };

  uint64_t nonzero = 0;
  uint64_t before = allocations.load();

  // Frame 0: [L, Object id=10 muted].
  mix->beginCycle();
  assert(mix->prepare(frame0Obj, 0, noFuture, resolve, fixed));
  uint32_t ev0 = 0;
  assert(mix->render(frame0Obj, 0, ev0, 0, samples, 0, nonzero));
  mix->finishCycle();
  assert(mix->retireInactive() == 0);
  assert(mix->channels == 2);
  assert(mix->knownLabels[0] == 0 && mix->knownLabels[1] == 24);
  assert(mix->knownIds[1] == 10);
  auto *leftSlot = mix->slot(key(0, UINT32_MAX), false, 0);
  auto *objSlot = mix->slot(key(24, 10), true, 24);
  assert(leftSlot && objSlot);
  for (uint32_t i = 0; i < samples; i++) {
    assert(leftSlot->buffer[i] == 0.25f);
    assert(objSlot->buffer[i] == 0.0f);
  }

  // Path 1: same-segment [Unknown, Unknown] continuation must NOT look ahead
  // and must preserve [L, Object id=10].
  uint32_t sameSegLookaheadCalls = 0;
  auto queuedBedFuture = [&](size_t i, NspFrame &out) {
    sameSegLookaheadCalls++;
    if (i == 0) {
      out = frame3BedDecl;
      return true;
    }
    return false;
  };
  mix->beginCycle();
  for (uint32_t i = 0; i < mix->slotCount; i++)
    if (mix->slots[i].inUse)
      prepareBuffer(mix->slots[i]);
  assert(mix->prepare(frame1SameSegUnknown, samples, queuedBedFuture, resolve,
                      fixed));
  assert(sameSegLookaheadCalls == 0);
  assert(mix->knownLabels[0] == 0 && mix->knownLabels[1] == 24);
  assert(mix->knownIds[1] == 10);
  uint32_t ev1 = 0;
  assert(
      mix->render(frame1SameSegUnknown, samples, ev1, 0, samples, 0, nonzero));
  mix->finishCycle();
  assert(mix->retireInactive() == 0);
  for (uint32_t i = 0; i < samples; i++) {
    assert(leftSlot->buffer[i] == 0.25f);
    assert(objSlot->buffer[i] == 0.0f);
  }

  // Negative check: same-width new-segment [Unknown, Unknown] without a
  // same-segment future declaration fails without mutating routes.
  assert(!mix->prepare(frame2NewSegUnknown, samples * 2, noFuture, resolve,
                       fixed));
  assert(mix->knownLabels[1] == 24 && mix->knownIds[1] == 10);

  // Negative check: lookahead must not cross another new-segment boundary.
  NspFrame laterSegmentDecl = frame3BedDecl;
  laterSegmentDecl.reserved = NSP_FRAME_FLAG_NEW_SEGMENT;
  auto crossSegFuture = [&](size_t i, NspFrame &out) {
    if (i == 0) {
      out = laterSegmentDecl;
      return true;
    }
    return false;
  };
  assert(!mix->prepare(frame2NewSegUnknown, samples * 2, crossSegFuture,
                       resolve, fixed));
  assert(mix->knownLabels[1] == 24 && mix->knownIds[1] == 10);

  // Path 2: same-width new-segment [Unknown, Unknown] with queued [L, R]
  // declaration resolves [L, R] via lookahead, retires Object id=10, and
  // renders 0.50f on Right.
  uint32_t newSegLookaheadCalls = 0;
  auto newSegFuture = [&](size_t i, NspFrame &out) {
    newSegLookaheadCalls++;
    if (i == 0) {
      out = frame3BedDecl;
      return true;
    }
    return false;
  };
  mix->beginCycle();
  for (uint32_t i = 0; i < mix->slotCount; i++)
    if (mix->slots[i].inUse)
      prepareBuffer(mix->slots[i]);
  assert(mix->prepare(frame2NewSegUnknown, samples * 2, newSegFuture, resolve,
                      fixed));
  assert(newSegLookaheadCalls == 1);
  assert(mix->knownLabels[0] == 0 && mix->knownLabels[1] == 1);
  assert(mix->knownIds[1] == UINT32_MAX);
  uint32_t ev2 = 0;
  assert(mix->render(frame2NewSegUnknown, samples * 2, ev2, 0, samples, 0,
                     nonzero));
  mix->finishCycle();
  assert(mix->retireInactive() == 1);
  auto *rightSlot = mix->slot(key(1, UINT32_MAX), false, 1);
  assert(rightSlot);
  for (uint32_t i = 0; i < samples; i++) {
    assert(leftSlot->buffer[i] == 0.25f);
    assert(rightSlot->buffer[i] == 0.50f);
  }
  assert(allocations.load() == before);

  // Differential check against Reference across both paths (including two
  // consecutive Unknown frames at the start of the new segment).
  Frame df0{}, df1{}, df2{}, df3{}, df4{};
  df0.start = 0;
  df0.view = frame0Obj;
  df1.start = samples;
  df1.view = frame1SameSegUnknown;
  df2.start = samples * 2;
  df2.view = frame2NewSegUnknown;
  df3.start = samples * 3;
  df3.view = frame1SameSegUnknown; // second Unknown frame in new segment
  df4.start = samples * 4;
  df4.view = frame3BedDecl;
  std::vector<Frame> seq{df0, df1, df2, df3, df4};
  differential(seq, 64, "same-width-new-segment-and-unknown-continuation");

  printf("{\"case\":\"same-width-new-segment-and-unknown-continuation\","
         "\"sameSegLookaheadCalls\":%u,\"newSegLookaheadCalls\":%u,"
         "\"ch1Label\":%u,\"rightOutput\":%.2f,\"kernelHeapAllocations\":0,"
         "\"passed\":true}\n",
         sameSegLookaheadCalls, newSegLookaheadCalls,
         unsigned(mix->knownLabels[1]), rightSlot->buffer[0]);
}
static void droppedNewSegmentBoundaryTest() {
  constexpr uint32_t samples = 40;
  std::vector<int32_t> pcm(size_t(2) * samples);
  for (uint32_t i = 0; i < samples; i++) {
    pcm[size_t(i) * 2 + 0] = 2097152; // 0.25f
    pcm[size_t(i) * 2 + 1] = 4194304; // 0.50f
  }
  uint8_t objLabels[2]{0, 24};
  uint8_t unknownLabels[2]{255, 255};
  uint8_t bedLabels[2]{0, 1};
  NspObject obj{10, 1};
  NspEvent muteObj{};
  muteObj.id = 10;
  muteObj.flags = 1;
  muteObj.sample_pos = 0;
  muteObj.pos[0] = 0.5;
  muteObj.pos[1] = 1.0;
  muteObj.pos[2] = 0.0;
  muteObj.gain_db = -128.f;
  muteObj.ramp = 0;

  NspFrame frameObj{pcm.data(), objLabels, &obj,    &muteObj, 0, 48000,
                    samples,    2,         1,       1,        0};
  NspFrame frameNewSegUnknown{pcm.data(),
                              unknownLabels,
                              nullptr,
                              nullptr,
                              0,
                              48000,
                              samples,
                              2,
                              0,
                              0,
                              NSP_FRAME_FLAG_NEW_SEGMENT};
  NspFrame frameUnknown{pcm.data(), unknownLabels, nullptr, nullptr, 0, 48000,
                        samples,    2,             0,       0,       0};
  NspFrame frameBedDecl{pcm.data(), bedLabels, nullptr, nullptr, 0, 48000,
                        samples,    2,         0,       0,       0};
  NspFrame frameNewSegBedDecl = frameBedDecl;
  frameNewSegBedDecl.reserved = NSP_FRAME_FLAG_NEW_SEGMENT;

  auto noFuture = [](size_t, NspFrame &) { return false; };

  auto makePrepare = [&](SpatialMixer &mix, Buffers &buffers) {
    return [&](SpatialMixer::Slot &s) {
      s.buffer = buffers.data.data() + size_t(&s - mix.slots.data()) * 4096;
      memset(s.buffer, 0, samples * 4);
    };
  };

  auto renderFrame0 = [&](SpatialMixer &mix, Buffers &buffers,
                          uint64_t &nonzero) {
    auto prepareBuffer = makePrepare(mix, buffers);
    auto resolve = [&](uint8_t lbl, uint32_t id) -> SpatialMixer::Slot * {
      auto *s = mix.slot(key(lbl, id), lbl == 24, lbl);
      if (s && !s->buffer)
        prepareBuffer(*s);
      return s;
    };
    mix.beginCycle();
    assert(mix.prepare(frameObj, 0, noFuture, resolve, fixed));
    uint32_t ev = 0;
    assert(mix.render(frameObj, 0, ev, 0, samples, 0, nonzero));
    mix.finishCycle();
    assert(mix.retireInactive() == 0);
    assert(mix.knownLabels[0] == 0 && mix.knownLabels[1] == 24);
    assert(mix.knownIds[1] == 10);
  };

  Buffers buffers;
  uint64_t nonzero = 0;

  // Case 1: [L, muted Object #10] -> dropped NEW_SEGMENT [255,255] ->
  // playable [255,255] -> queued [L,R].
  uint32_t droppedOpenerLookaheadCalls = 0;
  float droppedOpenerRightOutput = 0.f;
  {
    auto mix = std::make_unique<SpatialMixer>();
    auto prepareBuffer = makePrepare(*mix, buffers);
    auto resolve = [&](uint8_t lbl, uint32_t id) -> SpatialMixer::Slot * {
      auto *s = mix->slot(key(lbl, id), lbl == 24, lbl);
      if (s && !s->buffer)
        prepareBuffer(*s);
      return s;
    };
    uint64_t before = allocations.load();
    renderFrame0(*mix, buffers, nonzero);

    // Drop wholly late NEW_SEGMENT [255, 255] opener.
    uint32_t evDrop = 0;
    assert(mix->skipFrame(frameNewSegUnknown, samples, evDrop, nullptr, false));
    assert(mix->pendingSegmentBoundary);

    // Negative check: without a queued declaration, playable [255, 255] fails
    // and preserves pendingSegmentBoundary and prior routes.
    assert(!mix->prepare(frameUnknown, samples * 2, noFuture, resolve, fixed));
    assert(mix->pendingSegmentBoundary);
    assert(mix->knownLabels[1] == 24 && mix->knownIds[1] == 10);

    // Negative check: invalid dropped declaration (out-of-range object channel)
    // fails atomically without clearing pendingSegmentBoundary.
    NspObject badObj{99, 2};
    NspFrame badDecl{pcm.data(), bedLabels, &badObj, nullptr, 0, 48000,
                     samples,    2,         1,       0,       0};
    uint32_t evBad = 0;
    assert(!mix->skipFrame(badDecl, samples * 2, evBad, nullptr, false));
    assert(mix->pendingSegmentBoundary);
    assert(mix->knownLabels[1] == 24 && mix->knownIds[1] == 10);

    // Playable [255, 255] with queued [L, R] resolves [L, R] via lookahead.
    auto queuedBed = [&](size_t i, NspFrame &out) {
      droppedOpenerLookaheadCalls++;
      if (i == 0) {
        out = frameBedDecl;
        return true;
      }
      return false;
    };
    mix->beginCycle();
    for (uint32_t i = 0; i < mix->slotCount; i++)
      if (mix->slots[i].inUse)
        prepareBuffer(mix->slots[i]);
    assert(mix->prepare(frameUnknown, samples * 2, queuedBed, resolve, fixed));
    assert(droppedOpenerLookaheadCalls == 1);
    assert(!mix->pendingSegmentBoundary);
    assert(mix->knownLabels[0] == 0 && mix->knownLabels[1] == 1);
    assert(mix->knownIds[1] == UINT32_MAX);
    uint32_t evPlay = 0;
    assert(mix->render(frameUnknown, samples * 2, evPlay, 0, samples, 0,
                       nonzero));
    mix->finishCycle();
    assert(mix->retireInactive() == 1);
    auto *leftSlot = mix->slot(key(0, UINT32_MAX), false, 0);
    auto *rightSlot = mix->slot(key(1, UINT32_MAX), false, 1);
    assert(leftSlot && rightSlot);
    droppedOpenerRightOutput = rightSlot->buffer[0];
    for (uint32_t i = 0; i < samples; i++) {
      assert(leftSlot->buffer[i] == 0.25f);
      assert(rightSlot->buffer[i] == 0.50f);
    }
    assert(allocations.load() == before);
  }

  // Case 2: [L, muted Object #10] -> dropped NEW_SEGMENT [255,255] ->
  // dropped [255,255] -> dropped complete [L,R] -> playable [255,255] with
  // empty lookahead.
  uint32_t droppedDeclLookaheadCalls = 0;
  {
    auto mix = std::make_unique<SpatialMixer>();
    auto prepareBuffer = makePrepare(*mix, buffers);
    auto resolve = [&](uint8_t lbl, uint32_t id) -> SpatialMixer::Slot * {
      auto *s = mix->slot(key(lbl, id), lbl == 24, lbl);
      if (s && !s->buffer)
        prepareBuffer(*s);
      return s;
    };
    uint64_t before = allocations.load();
    renderFrame0(*mix, buffers, nonzero);

    uint32_t ev1 = 0, ev2 = 0, ev3 = 0;
    assert(mix->skipFrame(frameNewSegUnknown, samples, ev1, nullptr, false));
    assert(mix->pendingSegmentBoundary);
    assert(mix->skipFrame(frameUnknown, samples * 2, ev2, nullptr, false));
    assert(mix->pendingSegmentBoundary);
    assert(mix->skipFrame(frameBedDecl, samples * 3, ev3, nullptr, false));
    assert(!mix->pendingSegmentBoundary);
    assert(!mix->routesValid);
    assert(mix->knownLabels[0] == 0 && mix->knownLabels[1] == 1);
    assert(mix->knownIds[1] == UINT32_MAX);

    auto countingNoFuture = [&](size_t, NspFrame &) {
      droppedDeclLookaheadCalls++;
      return false;
    };
    mix->beginCycle();
    for (uint32_t i = 0; i < mix->slotCount; i++)
      if (mix->slots[i].inUse)
        prepareBuffer(mix->slots[i]);
    assert(mix->prepare(frameUnknown, samples * 4, countingNoFuture, resolve,
                        fixed));
    assert(droppedDeclLookaheadCalls == 0);
    assert(mix->routesValid);
    uint32_t ev4 = 0;
    assert(mix->render(frameUnknown, samples * 4, ev4, 0, samples, 0, nonzero));
    mix->finishCycle();
    assert(mix->retireInactive() == 1);
    auto *rightSlot = mix->slot(key(1, UINT32_MAX), false, 1);
    assert(rightSlot);
    for (uint32_t i = 0; i < samples; i++)
      assert(rightSlot->buffer[i] == 0.50f);
    assert(allocations.load() == before);
  }

  // Case 3: dropped NEW_SEGMENT opener that already carries complete [L, R].
  {
    auto mix = std::make_unique<SpatialMixer>();
    auto prepareBuffer = makePrepare(*mix, buffers);
    auto resolve = [&](uint8_t lbl, uint32_t id) -> SpatialMixer::Slot * {
      auto *s = mix->slot(key(lbl, id), lbl == 24, lbl);
      if (s && !s->buffer)
        prepareBuffer(*s);
      return s;
    };
    uint64_t before = allocations.load();
    renderFrame0(*mix, buffers, nonzero);

    uint32_t ev1 = 0;
    assert(mix->skipFrame(frameNewSegBedDecl, samples, ev1, nullptr, false));
    assert(!mix->pendingSegmentBoundary);
    assert(!mix->routesValid);

    mix->beginCycle();
    for (uint32_t i = 0; i < mix->slotCount; i++)
      if (mix->slots[i].inUse)
        prepareBuffer(mix->slots[i]);
    assert(mix->prepare(frameUnknown, samples * 2, noFuture, resolve, fixed));
    uint32_t ev2 = 0;
    assert(mix->render(frameUnknown, samples * 2, ev2, 0, samples, 0, nonzero));
    mix->finishCycle();
    assert(mix->retireInactive() == 1);
    auto *rightSlot = mix->slot(key(1, UINT32_MAX), false, 1);
    assert(rightSlot);
    for (uint32_t i = 0; i < samples; i++)
      assert(rightSlot->buffer[i] == 0.50f);
    assert(allocations.load() == before);
  }

  // Case 4: partially rendered NEW_SEGMENT [255, 255] boundary frame must NOT
  // be invalidated or re-armed when retired via skipFrame (both with
  // mappedStart == start and after simulated device-recovery mappedStart reset
  // when alreadyRendered == true).
  {
    auto mix = std::make_unique<SpatialMixer>();
    auto prepareBuffer = makePrepare(*mix, buffers);
    auto resolve = [&](uint8_t lbl, uint32_t id) -> SpatialMixer::Slot * {
      auto *s = mix->slot(key(lbl, id), lbl == 24, lbl);
      if (s && !s->buffer)
        prepareBuffer(*s);
      return s;
    };
    uint64_t before = allocations.load();
    renderFrame0(*mix, buffers, nonzero);

    auto queuedBed = [&](size_t i, NspFrame &out) {
      if (i == 0) {
        out = frameBedDecl;
        return true;
      }
      return false;
    };
    mix->beginCycle();
    for (uint32_t i = 0; i < mix->slotCount; i++)
      if (mix->slots[i].inUse)
        prepareBuffer(mix->slots[i]);
    assert(mix->prepare(frameNewSegUnknown, samples, queuedBed, resolve,
                        fixed));
    assert(!mix->pendingSegmentBoundary);
    assert(mix->routesValid);
    assert(mix->mappedStart == samples);
    uint32_t evPart = 0;
    assert(mix->render(frameNewSegUnknown, samples, evPart, 0, samples / 2, 0,
                       nonzero));
    mix->finishCycle();
    assert(mix->retireInactive() == 1);

    // Retiring the remainder with alreadyRendered=false still sees
    // mappedStart == samples and must not re-arm pendingSegmentBoundary.
    assert(mix->skipFrame(frameNewSegUnknown, samples, evPart, nullptr, false));
    assert(!mix->pendingSegmentBoundary);
    assert(mix->routesValid);

    // Simulating #71 device recovery mid-frame (mappedStart cleared,
    // routesValid=false, knownLabels preserved) + skipFrame with
    // alreadyRendered=true must also not re-arm pendingSegmentBoundary.
    mix->mappedStart = UINT64_MAX;
    mix->routesValid = false;
    assert(mix->skipFrame(frameNewSegUnknown, samples, evPart, nullptr, true));
    assert(!mix->pendingSegmentBoundary);

    // Next playable [255, 255] with empty lookahead rebuilds [L, R] cleanly.
    uint32_t postPartialLookaheadCalls = 0;
    auto countingNoFuture = [&](size_t, NspFrame &) {
      postPartialLookaheadCalls++;
      return false;
    };
    mix->beginCycle();
    for (uint32_t i = 0; i < mix->slotCount; i++)
      if (mix->slots[i].inUse)
        prepareBuffer(mix->slots[i]);
    assert(mix->prepare(frameUnknown, samples * 2, countingNoFuture, resolve,
                        fixed));
    assert(postPartialLookaheadCalls == 0);
    assert(mix->routesValid);
    uint32_t evNext = 0;
    assert(mix->render(frameUnknown, samples * 2, evNext, 0, samples, 0,
                       nonzero));
    mix->finishCycle();
    auto *rightSlot = mix->slot(key(1, UINT32_MAX), false, 1);
    assert(rightSlot);
    for (uint32_t i = 0; i < samples; i++)
      assert(rightSlot->buffer[i] == 0.50f);
    assert(allocations.load() == before);
  }

  printf("{\"case\":\"dropped-new-segment-boundary\","
         "\"droppedOpenerLookaheadCalls\":%u,"
         "\"droppedDeclLookaheadCalls\":%u,"
         "\"rightOutput\":%.2f,\"kernelHeapAllocations\":0,\"passed\":true}\n",
         droppedOpenerLookaheadCalls, droppedDeclLookaheadCalls,
         droppedOpenerRightOutput);
}
static void runAllTests() {
  ringTest();
  churnTest();
  prepareAtomicityTest();
  bedPoseEvictionAndAliasingTest();
  bedLabelTest();
  objectToBedShrinkAndResumeTest();
  sameWidthNewSegmentAndUnknownContinuationTest();
  droppedNewSegmentBoundaryTest();
  primaryBedFallbackCoordinatesTest();
  bedGainAndMuteSentinelTest();
  truehdCrossFrameEvoOffsetRenderTest();
  dualLfeHeadroomTest();
  drcGainRampingTest();
  drcConfigResolutionTest();
  for (uint32_t channels : {16u, 32u, 128u})
    for (uint32_t period : {32u, 480u, 4096u}) {
      Synthetic data(channels, 40, true, channels == 16);
      differential(data.frames, period, "sparse-id-ramp-unknown-layout");
    }
  Synthetic beds(8, 40, false, false);
  for (size_t f = 0; f < beds.frames.size(); f++) {
    uint8_t labels[] = {0, 1, 2, 3, 23, 4, 5, 6};
    for (size_t ch = 0; ch < 8; ch++)
      beds.labels[f][ch] = labels[ch];
    beds.frames[f].view.object_count = 0;
    beds.frames[f].view.event_count = 0;
  }
  differential(beds.frames, 480, "static-bed-duplicate-lfe");
  fallbackBeds = true;
  differential(beds.frames, 480, "unsupported-bed-dynamic-position");
  fallbackBeds = false;
  Synthetic large(16, 1536, false, true);
  differential(large.frames, 480, "joc-size-gain-boundaries");
}
#ifdef _WIN32
int wmain(int argc, wchar_t **argv) {
  runAllTests();
  if (argc == 4) {
    fixture(argv[1], argv[2], 1);
    fixture(argv[1], argv[3], 2);
  } else
    assert(argc == 1);
  benchmark();
  return 0;
}
#else
int main() {
  runAllTests();
  benchmark();
  return 0;
}
#endif
