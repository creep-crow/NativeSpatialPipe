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
static_assert(sizeof(NspDrcEvent) == 16, "NspDrcEvent ABI size mismatch");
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
  const NspDrcEvent *drcEvents = nullptr;
  uint32_t drcEventCount = 0;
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
  uint32_t drcEventCursor = 0;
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
        drcAppliedStart = frame.start;
        drcEventCursor = 0;
        if (newSegment) {
          drcFromGain = 1.;
          drcGain = 1.;
          drcAt = int64_t(frame.start);
          drcRamp = 0;
        }
        if (!(frame.drcEvents && frame.drcEventCount > 0)) {
          if ((frame.loudness.reserved & NSP_LOUDNESS_FLAG_DRC_HOLD) == 0) {
            double target = (frame.loudness.drc_gain > 0.f &&
                             std::isfinite(frame.loudness.drc_gain))
                                ? double(frame.loudness.drc_gain)
                                : 1.;
            if (target != drcGain) {
              double current = drcGainAt(int64_t(frame.start));
              drcFromGain = current;
              drcGain = target;
              drcAt = int64_t(frame.start);
              drcRamp = frame.loudness.drc_ramp_duration;
            }
          }
        }
      }
      if (drcEnabled && frame.drcEvents) {
        while (drcEventCursor < frame.drcEventCount &&
               frame.drcEvents[drcEventCursor].sample_pos <= uint64_t(sample)) {
          const auto &e = frame.drcEvents[drcEventCursor++];
          double current = drcGainAt(int64_t(e.sample_pos));
          double target = (e.gain > 0.f && std::isfinite(e.gain))
                              ? double(e.gain)
                              : 1.;
          drcFromGain = current;
          drcGain = target;
          drcAt = int64_t(e.sample_pos);
          drcRamp = e.ramp;
        }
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
                           events[index], &frames[index].loudness, false,
                           frames[index].drcEvents,
                           frames[index].drcEventCount));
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
    assert(mix.prepare(f, frame.start, future, resolve, fixed) == SpatialMixer::PrepareResult::Ready);
    uint32_t offset = uint32_t(sample - frame.start),
             count = std::min(n - k, f.samples - offset);
    assert(mix.render(f, frame.start, events[index], offset, count, k, nonzero,
                      &frame.loudness, frame.drcEvents, frame.drcEventCount));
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
    assert(mix->prepare(f, start, noFuture, resolve, fixed) == SpatialMixer::PrepareResult::Ready);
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
  assert(multiMix->prepare(frameA, 0, noFuture, multiResolve, fixed) == SpatialMixer::PrepareResult::Ready);
  uint32_t evA = 0, evB = 0;
  assert(multiMix->render(frameA, 0, evA, 0, 240, 0, nonzero));
  assert(multiMix->prepare(frameB, 240, noFuture, multiResolve, fixed) == SpatialMixer::PrepareResult::Ready);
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
  assert(multiMix->prepare(frameB, 240, noFuture, multiResolve, fixed) == SpatialMixer::PrepareResult::Ready);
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
  assert(mix->prepare(baseFrame, 100, noFuture, baseResolve, fixed) == SpatialMixer::PrepareResult::Ready);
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
  assert(mix->prepare(missingIdFrame, 200, noFuture, baseResolve, fixed,
                      [&](SpatialMixer::Slot &) { cleaned++; }) ==
         SpatialMixer::PrepareResult::InvalidMediaType);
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
  assert(mix->prepare(failResolveFrame, 300, noFuture, failingResolve, fixed,
                      [&](SpatialMixer::Slot &) { cleaned++; }) ==
         SpatialMixer::PrepareResult::InvalidMediaType);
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
    // Cycle 1: establish an unrouted muted bed channel 0 pose
    // (lastActiveCycle == 1, routesValid == false).
    uint8_t bedLabel = 0;
    NspEvent muteBed{};
    muteBed.id = bedPoseId;
    muteBed.sample_pos = 0;
    muteBed.gain_db = -128.f;
    NspFrame f1{pcm1.data(), &bedLabel, nullptr, &muteBed, 0, 48000,
                period,      1,         0,       1,        0};
    mix->beginCycle();
    uint32_t ev = 0;
    uint64_t nonzero = 0;
    assert(mix->apply(f1, ev, 0));
    mix->finishCycle();
    // Cycle 2: fill all 511 remaining pose entries while bed 0 stays unrouted
    // so bed 0 has the oldest lastActiveCycle (1) and is not in routes[].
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
    ev = 0;
    assert(mix->apply(f2, ev, period));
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
    assert(mix->prepare(f3, period * 2, noFuture, resolve, fixed) == SpatialMixer::PrepareResult::Ready);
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
    // Cycle 1: establish an unrouted -128 dB bed mute on ch1
    // (lastActiveCycle == 1, routesValid == false).
    uint8_t cycle1Labels[2]{24, 1};
    NspObject obj1000{1000u, 0};
    NspEvent muteBed1{};
    muteBed1.id = bed1Id;
    muteBed1.sample_pos = 0;
    muteBed1.gain_db = -128.f;
    NspFrame f1{pcm2.data(), cycle1Labels, &obj1000, &muteBed1, 0, 48000,
                period,      2,            1,        1,         0};
    mix->beginCycle();
    uint32_t ev = 0;
    uint64_t nonzero = 0;
    assert(mix->apply(f1, ev, 0));
    mix->finishCycle();
    // Cycle 2: apply IDs 1000..1510 to fill all 512 poses so unrouted muted
    // bed 1 has the oldest lastActiveCycle (1) and is not in routes[].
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
    ev = 0;
    assert(mix->apply(f2, ev, period));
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
    assert(mix->prepare(f3, period * 2, noFuture, resolve, fixed) == SpatialMixer::PrepareResult::Ready);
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
    assert(mix->prepare(f1, 0, noFuture, resolve, fixed) == SpatialMixer::PrepareResult::Ready);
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
    assert(mix->prepare(f3, period * 2, noFuture, resolve, fixed) == SpatialMixer::PrepareResult::Ready);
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
    assert(mix->prepare(f1, 0, noFuture, resolve, fixed) == SpatialMixer::PrepareResult::Ready);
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
    assert(mix->prepare(badFrame, period, noFuture, resolve, fixed) == SpatialMixer::PrepareResult::InvalidMediaType);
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
    assert(mix->prepare(failPass2, period * 2, noFuture, resolve, fixed) == SpatialMixer::PrepareResult::InvalidMediaType);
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
    assert(mix->prepare(f1, 0, noFuture, resolve, fixed) == SpatialMixer::PrepareResult::Ready);
    mix->finishCycle();
    assert(mix->findPose(bed0Id) != nullptr);
    assert(mix->findPose(bed1Id) != nullptr);
    // Cycle 2: shrink layout to bed 0 only (immediately freeing removed bed 1),
    // then fill the remaining 511 poses so all 512 entries are full.
    uint8_t oneBed = 0;
    for (uint32_t i = 0; i < SpatialMixer::maxPoses - 1; i++) {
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
                SpatialMixer::maxPoses - 1,
                0};
    mix->beginCycle();
    for (uint32_t i = 0; i < mix->slotCount; i++)
      if (mix->slots[i].inUse)
        prepareBuffer(mix->slots[i]);
    assert(mix->prepare(f2, period, noFuture, resolve, fixed) == SpatialMixer::PrepareResult::Ready);
    assert(mix->findPose(bed1Id) == nullptr);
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
    assert(mix->prepare(f, invalid, noFuture, resolve,
                         SpatialMixer::fixedPosition) == SpatialMixer::PrepareResult::InvalidMediaType);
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
  bool frame0PrepareOk =
      mix->prepare(frame0, 0, noFuture, resolve, fixed) ==
      SpatialMixer::PrepareResult::Ready;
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
      mix->prepare(frame1Bed, samples, noFuture, resolve, fixed) ==
      SpatialMixer::PrepareResult::Ready;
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
  assert(mix->prepare(staleBed, samples * 2, noFuture, resolve, fixed) == SpatialMixer::PrepareResult::InvalidMediaType);
  assert(mix->channels == 3);

  // Negative check: 4-channel object frame missing an object ID for label 24
  // is rejected without mutating routes.
  NspFrame missingObjId{pcm4.data(), labels4, nullptr, nullptr, 0, 48000,
                        samples,     4,       0,       0,       0};
  assert(mix->prepare(missingObjId, samples * 2, noFuture, resolve, fixed) == SpatialMixer::PrepareResult::InvalidMediaType);
  assert(mix->channels == 3);

  // Frame 2: resume 4-channel Atmos object layout.
  mix->beginCycle();
  for (uint32_t i = 0; i < mix->slotCount; i++)
    if (mix->slots[i].inUse)
      prepareBuffer(mix->slots[i]);
  bool frame2PrepareOk =
      mix->prepare(frame2Resume, samples * 2, noFuture, resolve, fixed) ==
      SpatialMixer::PrepareResult::Ready;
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
  assert(mix->prepare(frame0Obj, 0, noFuture, resolve, fixed) == SpatialMixer::PrepareResult::Ready);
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
                      fixed) == SpatialMixer::PrepareResult::Ready);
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
  assert(mix->prepare(frame2NewSegUnknown, samples * 2, noFuture, resolve,
                       fixed) ==
           SpatialMixer::PrepareResult::NeedMoreData);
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
  assert(mix->prepare(frame2NewSegUnknown, samples * 2, crossSegFuture,
                       resolve, fixed) == SpatialMixer::PrepareResult::InvalidMediaType);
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
                      fixed) == SpatialMixer::PrepareResult::Ready);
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
    assert(mix.prepare(frameObj, 0, noFuture, resolve, fixed) == SpatialMixer::PrepareResult::Ready);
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
    assert(mix->prepare(frameUnknown, samples * 2, noFuture, resolve, fixed) ==
           SpatialMixer::PrepareResult::NeedMoreData);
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
    assert(mix->prepare(frameUnknown, samples * 2, queuedBed, resolve, fixed) == SpatialMixer::PrepareResult::Ready);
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
                        fixed) == SpatialMixer::PrepareResult::Ready);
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
    assert(mix->prepare(frameUnknown, samples * 2, noFuture, resolve, fixed) == SpatialMixer::PrepareResult::Ready);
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
                        fixed) == SpatialMixer::PrepareResult::Ready);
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

    // Real device recovery mid-frame (slots/routes cleared, mappedStart reset,
    // routesValid=false, knownLabels preserved) + skipFrame with
    // alreadyRendered=true must not re-arm pendingSegmentBoundary.
    mix->resetForDeviceRecovery();
    assert(!mix->routesValid);
    assert(mix->mappedStart == UINT64_MAX);
    assert(mix->slotCount == 0);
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
                        fixed) == SpatialMixer::PrepareResult::Ready);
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

  // Case 5: fully skipped NEW_SEGMENT [255, 255] opener across
  // resetForDeviceRecovery() (both recovery-before-skip and skip-before-recovery)
  // must preserve pendingSegmentBoundary and DRC ramp continuity, reject empty
  // lookahead atomically, and resolve queued [L, R] via lookahead.
  for (bool recoverBeforeSkip : {true, false}) {
    auto mix = std::make_unique<SpatialMixer>();
    mix->drcEnabled = true;
    auto prepareBuffer = makePrepare(*mix, buffers);
    auto resolve = [&](uint8_t lbl, uint32_t id) -> SpatialMixer::Slot * {
      auto *s = mix->slot(key(lbl, id), lbl == 24, lbl);
      if (s && !s->buffer)
        prepareBuffer(*s);
      return s;
    };
    NspFrameLoudness loud0{1.0f, 0, NSP_DIALOGUE_LEVEL_NONE, 0};
    NspFrameLoudness loudDrop{0.5f, samples, NSP_DIALOGUE_LEVEL_NONE, 0};
    NspFrameLoudness loudResume{1.0f, samples, NSP_DIALOGUE_LEVEL_NONE, 0};

    uint64_t before = allocations.load();
    mix->beginCycle();
    assert(mix->prepare(frameObj, 0, noFuture, resolve, fixed) == SpatialMixer::PrepareResult::Ready);
    uint32_t ev0 = 0;
    assert(mix->render(frameObj, 0, ev0, 0, samples, 0, nonzero, &loud0));
    mix->finishCycle();

    uint32_t evDrop = 0;
    if (recoverBeforeSkip) {
      mix->resetForDeviceRecovery();
      assert(!mix->routesValid && mix->slotCount == 0);
      assert(mix->skipFrame(frameNewSegUnknown, samples, evDrop, &loudDrop,
                            false));
    } else {
      assert(mix->skipFrame(frameNewSegUnknown, samples, evDrop, &loudDrop,
                            false));
      assert(mix->pendingSegmentBoundary);
      mix->resetForDeviceRecovery();
    }
    assert(mix->pendingSegmentBoundary);
    assert(!mix->routesValid);

    // Without a queued declaration, playable [255, 255] must fail atomically.
    mix->beginCycle();
    assert(mix->prepare(frameUnknown, samples * 2, noFuture, resolve, fixed) ==
           SpatialMixer::PrepareResult::NeedMoreData);
    assert(mix->pendingSegmentBoundary);
    assert(!mix->routesValid);
    assert(mix->knownLabels[1] == 24 && mix->knownIds[1] == 10);

    // With queued [L, R], lookahead resolves the new segment and DRC starts at
    // 0.5 (target of skipped opener) ramping to 1.0.
    uint32_t lookaheadCalls = 0;
    auto queuedBed = [&](size_t i, NspFrame &out) {
      lookaheadCalls++;
      if (i == 0) {
        out = frameBedDecl;
        return true;
      }
      return false;
    };
    assert(mix->prepare(frameUnknown, samples * 2, queuedBed, resolve, fixed) == SpatialMixer::PrepareResult::Ready);
    assert(lookaheadCalls == 1);
    assert(!mix->pendingSegmentBoundary);
    assert(mix->routesValid);
    assert(mix->knownLabels[0] == 0 && mix->knownLabels[1] == 1);
    assert(mix->knownIds[1] == UINT32_MAX);
    uint32_t evPlay = 0;
    assert(mix->render(frameUnknown, samples * 2, evPlay, 0, samples, 0,
                       nonzero, &loudResume));
    mix->finishCycle();
    auto *leftSlot = mix->slot(key(0, UINT32_MAX), false, 0);
    auto *rightSlot = mix->slot(key(1, UINT32_MAX), false, 1);
    assert(leftSlot && rightSlot);
    for (uint32_t i = 0; i < samples; i++) {
      double drc = 0.5 + (1.0 - 0.5) * (double(i) / double(samples));
      assert(std::fabs(leftSlot->buffer[i] - float(0.25 * drc)) < 1e-6f);
      assert(std::fabs(rightSlot->buffer[i] - float(0.50 * drc)) < 1e-6f);
    }
    assert(allocations.load() == before);
  }

  printf("{\"case\":\"dropped-new-segment-boundary\","
         "\"droppedOpenerLookaheadCalls\":%u,"
         "\"droppedDeclLookaheadCalls\":%u,"
         "\"rightOutput\":%.2f,\"kernelHeapAllocations\":0,\"passed\":true}\n",
         droppedOpenerLookaheadCalls, droppedDeclLookaheadCalls,
         droppedOpenerRightOutput);
}
static void deviceRecoveryResetTest() {
  constexpr uint32_t samples = 480;
  auto noFuture = [](size_t, NspFrame &) { return false; };

  // 1. OAMD pose continuity (muted bed + attenuated positioned object) and
  //    DRC ramp continuity across mid-frame device recovery and TrueHD
  //    Unknown (255) continuation frames.
  {
    auto mix = std::make_unique<SpatialMixer>();
    mix->drcEnabled = true;
    Buffers buffers;
    auto prepareBuffer = [&](SpatialMixer::Slot &s, uint32_t n) {
      s.buffer = buffers.data.data() + size_t(&s - mix->slots.data()) * 4096;
      memset(s.buffer, 0, n * 4);
    };
    auto resolve = [&](uint8_t lbl, uint32_t id) -> SpatialMixer::Slot * {
      auto *s = mix->slot(key(lbl, id), lbl == 24 || fallbackBeds, lbl);
      if (s && !s->buffer)
        prepareBuffer(*s, samples);
      return s;
    };

    // Frame 0: 2 channels (L bed muted to -128 dB, dynamic object 101 at -6 dB
    // and ADM (1.0, 1.0, 0.5) -> Windows (1.0, 0.5, -1.0)), with a 480-sample
    // DRC ramp from 1.0 to 0.5.
    std::vector<int32_t> pcm(size_t(samples) * 2, 8388608);
    uint8_t labels0[2]{0, 24};
    NspObject obj0[1]{{101, 1}};
    NspEvent evs0[2]{};
    evs0[0].id = NSP_BED_EVENT_ID_FLAG | 0;
    evs0[0].flags = 0;
    evs0[0].sample_pos = 0;
    evs0[0].gain_db = -128.f;
    evs0[0].ramp = 0;
    evs0[1].id = 101;
    evs0[1].flags = 1;
    evs0[1].sample_pos = 0;
    evs0[1].pos[0] = 1.0;
    evs0[1].pos[1] = 1.0;
    evs0[1].pos[2] = 0.5;
    evs0[1].gain_db = -6.f;
    evs0[1].ramp = 0;
    NspFrame frame0{pcm.data(), labels0, obj0, evs0, 0, 48000,
                    samples,    2,       1,    2,    0};
    NspFrameLoudness loud0{0.5f, samples, NSP_DIALOGUE_LEVEL_NONE, 0};

    uint64_t before = allocations.load();
    uint32_t eventCursor = 0;
    uint64_t nonzero = 0;

    // Render first half of Frame 0 (samples 0..239).
    mix->beginCycle();
    assert(mix->prepare(frame0, 0, noFuture, resolve, fixed) == SpatialMixer::PrepareResult::Ready);
    assert(mix->routesValid);
    assert(mix->render(frame0, 0, eventCursor, 0, 240, 0, nonzero, &loud0));
    mix->finishCycle();
    assert(eventCursor == 2);

    const uint64_t savedCycleIndex = mix->cycleIndex;
    const uint32_t savedPoseCount = mix->poseCount;
    const double savedDrcFrom = mix->drcFromGain;
    const double savedDrcGain = mix->drcGain;
    const int64_t savedDrcAt = mix->drcAt;
    const uint32_t savedDrcRamp = mix->drcRamp;
    const uint64_t savedDrcAppliedStart = mix->drcAppliedStart;

    // Simulate output device recovery mid-frame.
    mix->resetForDeviceRecovery();
    assert(allocations.load() == before);
    assert(mix->slotCount == 0);
    assert(mix->activeSlotCount() == 0);
    assert(!mix->routesValid);
    assert(mix->mappedStart == UINT64_MAX);
    assert(mix->channels == 2);
    assert(mix->knownLabels[0] == 0 && mix->knownLabels[1] == 24);
    assert(mix->knownIds[0] == UINT32_MAX && mix->knownIds[1] == 101);
    assert(mix->cycleIndex == savedCycleIndex);
    assert(mix->poseCount == savedPoseCount);
    assert(mix->drcEnabled);
    assert(mix->drcFromGain == savedDrcFrom);
    assert(mix->drcGain == savedDrcGain);
    assert(mix->drcAt == savedDrcAt);
    assert(mix->drcRamp == savedDrcRamp);
    assert(mix->drcAppliedStart == savedDrcAppliedStart);
    for (uint32_t p = 0; p < mix->poseCount; p++)
      if (mix->poses[p].inUse)
        assert(mix->poses[p].slot == -1);

    // Failed resolve immediately after recovery must roll back cleanly and
    // leave routesValid false.
    uint32_t cleaned = 0;
    auto failingResolve = [&](uint8_t lbl, uint32_t id) -> SpatialMixer::Slot * {
      if (lbl == 24)
        return nullptr;
      return resolve(lbl, id);
    };
    mix->beginCycle();
    assert(mix->prepare(frame0, 0, noFuture, failingResolve, fixed,
                        [&](SpatialMixer::Slot &) { cleaned++; }) ==
           SpatialMixer::PrepareResult::InvalidMediaType);
    assert(cleaned == 1);
    assert(!mix->routesValid);
    assert(mix->mappedStart == UINT64_MAX);
    assert(mix->activeSlotCount() == 0);

    // Retry prepare on the same Frame 0 (same start == 0, events already
    // consumed) and render samples 240..479.
    assert(mix->prepare(frame0, 0, noFuture, resolve, fixed) == SpatialMixer::PrepareResult::Ready);
    assert(mix->routesValid);
    assert(mix->render(frame0, 0, eventCursor, 240, 240, 0, nonzero, &loud0));
    mix->finishCycle();

    const float expectedObjGain = float(std::pow(10.0, -6.0 / 20.0));
    const std::array<float, 3> expectedWinPos{1.0f, 0.5f, -1.0f};
    assert(mix->routes[0].slot != nullptr && mix->routes[1].slot != nullptr);
    for (uint32_t i = 0; i < 240; i++) {
      assert(mix->routes[0].slot->buffer[i] == 0.0f);
      double drc = 1.0 + (0.5 - 1.0) * (double(240 + i) / double(samples));
      float expected = float(double(expectedObjGain) * drc);
      assert(std::fabs(mix->routes[1].slot->buffer[i] - expected) < 1e-6f);
    }
    assert(mix->routes[1].slot->positioned);
    assert(mix->routes[1].slot->position == expectedWinPos);

    // 2. TrueHD continuation frame with Unknown (255) labels and empty
    //    lookahead after another device recovery.
    mix->resetForDeviceRecovery();
    uint8_t unknownLabels[2]{255, 255};
    NspFrame contFrame{pcm.data(), unknownLabels, nullptr, nullptr, 0, 48000,
                       samples,    2,             0,       0,       0};
    NspFrameLoudness contLoud{0.5f, 0, NSP_DIALOGUE_LEVEL_NONE, 0};
    uint32_t contEvent = 0;
    mix->beginCycle();
    assert(mix->prepare(contFrame, samples, noFuture, resolve, fixed) == SpatialMixer::PrepareResult::Ready);
    assert(mix->routesValid);
    assert(mix->activeSlotCount() == 2);
    assert(mix->render(contFrame, samples, contEvent, 0, samples, 0, nonzero,
                       &contLoud));
    mix->finishCycle();
    for (uint32_t i = 0; i < samples; i++) {
      assert(mix->routes[0].slot->buffer[i] == 0.0f);
      float expected = float(double(expectedObjGain) * 0.5);
      assert(std::fabs(mix->routes[1].slot->buffer[i] - expected) < 1e-6f);
    }
    assert(mix->routes[1].slot->positioned);
    assert(mix->routes[1].slot->position == expectedWinPos);
    assert(allocations.load() == before);
  }

  // 3. Re-evaluate static vs dynamic slot assignment and dual-LFE 0.5f scaling
  //    when recovering onto an endpoint with a different static speaker mask.
  {
    auto mix = std::make_unique<SpatialMixer>();
    Buffers buffers;
    auto prepareBuffer = [&](SpatialMixer::Slot &s) {
      s.buffer = buffers.data.data() + size_t(&s - mix->slots.data()) * 4096;
      memset(s.buffer, 0, samples * 4);
    };
    auto resolve = [&](uint8_t lbl, uint32_t id) -> SpatialMixer::Slot * {
      auto *s = mix->slot(key(lbl, id), lbl == 24 || fallbackBeds, lbl);
      if (s && !s->buffer)
        prepareBuffer(*s);
      return s;
    };
    std::vector<int32_t> pcm(size_t(samples) * 3, 8388608);
    uint8_t bedLabels[3]{0, 3, 23}; // L, LFE, LFE2
    uint8_t unknownLabels[3]{255, 255, 255};
    NspFrame frame0{pcm.data(), bedLabels, nullptr, nullptr, 0, 48000,
                    samples,    3,         0,       0,       0};
    NspFrame frame1{pcm.data(), unknownLabels, nullptr, nullptr, 0, 48000,
                    samples,    3,             0,       0,       0};
    uint64_t before = allocations.load();
    uint64_t nonzero = 0;
    uint32_t ev = 0;

    // Endpoint A: static beds -> LFE and LFE2 share one static slot at 0.5f.
    fallbackBeds = false;
    mix->beginCycle();
    assert(mix->prepare(frame0, 0, noFuture, resolve, fixed) == SpatialMixer::PrepareResult::Ready);
    assert(mix->activeSlotCount() == 2);
    assert(!mix->routes[1].slot->dynamic && !mix->routes[2].slot->dynamic);
    assert(mix->routes[1].slot == mix->routes[2].slot);
    assert(mix->routes[1].scale == 0.5f && mix->routes[2].scale == 0.5f);
    assert(mix->render(frame0, 0, ev, 0, samples, 0, nonzero));
    mix->finishCycle();
    assert(mix->routes[1].slot->buffer[0] == 1.0f);

    // Recover onto Endpoint B: fallback dynamic beds -> separate dynamic slots
    // with 1.0f scaling, even on an Unknown (255) continuation frame.
    mix->resetForDeviceRecovery();
    fallbackBeds = true;
    mix->beginCycle();
    assert(mix->prepare(frame1, samples, noFuture, resolve, fixed) == SpatialMixer::PrepareResult::Ready);
    assert(mix->activeSlotCount() == 3);
    assert(mix->routes[0].slot->dynamic && mix->routes[1].slot->dynamic &&
           mix->routes[2].slot->dynamic);
    assert(mix->routes[1].slot != mix->routes[2].slot);
    assert(mix->routes[1].scale == 1.0f && mix->routes[2].scale == 1.0f);
    assert(mix->render(frame1, samples, ev, 0, samples, 0, nonzero));
    mix->finishCycle();
    assert(mix->routes[1].slot->buffer[0] == 1.0f);
    assert(mix->routes[2].slot->buffer[0] == 1.0f);

    // Recover back onto Endpoint A: static LFE + LFE2 share 0.5f again.
    mix->resetForDeviceRecovery();
    fallbackBeds = false;
    mix->beginCycle();
    assert(mix->prepare(frame1, samples * 2, noFuture, resolve, fixed) == SpatialMixer::PrepareResult::Ready);
    assert(mix->activeSlotCount() == 2);
    assert(mix->routes[1].slot == mix->routes[2].slot);
    assert(mix->routes[1].scale == 0.5f && mix->routes[2].scale == 0.5f);
    assert(mix->render(frame1, samples * 2, ev, 0, samples, 0, nonzero));
    mix->finishCycle();
    assert(mix->routes[1].slot->buffer[0] == 1.0f);
    assert(allocations.load() == before);
  }
  puts("{\"case\":\"device-recovery-reset\",\"kernelHeapAllocations\":0,"
       "\"passed\":true}");
}
static void droppedFrameStateContinuityTest() {
  constexpr uint32_t auSamples = 40;
  auto noFuture = [](size_t, NspFrame &) { return false; };

  // 1. 40-sample AUs with device recovery + clock jump skipping B:
  //    Render A at gain 1, skip B whose DRC target ramps to 0.25 over its
  //    40 samples AND declares a changed 3-channel layout with object 202,
  //    then resume Unknown-label C with a 40-sample DRC ramp to 1.
  //    C must start at 0.25 (not 1.0) and use B's declared layout without
  //    binding audio objects during skipFrame.
  {
    auto mix = std::make_unique<SpatialMixer>();
    mix->drcEnabled = true;
    Buffers buffers;
    auto prepareBuffer = [&](SpatialMixer::Slot &s) {
      s.buffer = buffers.data.data() + size_t(&s - mix->slots.data()) * 4096;
      memset(s.buffer, 0, auSamples * 4);
    };
    auto resolve = [&](uint8_t lbl, uint32_t id) -> SpatialMixer::Slot * {
      auto *s = mix->slot(key(lbl, id), lbl == 24 || fallbackBeds, lbl);
      if (s && !s->buffer)
        prepareBuffer(*s);
      return s;
    };

    std::vector<int32_t> pcmA(size_t(auSamples) * 2, 8388608);
    uint8_t labelsA[2]{0, 24};
    NspObject objA[1]{{101, 1}};
    NspFrame frameA{pcmA.data(), labelsA, objA, nullptr, 0, 48000,
                    auSamples,   2,       1,    0,       0};
    NspFrameLoudness loudA{1.0f, 0, NSP_DIALOGUE_LEVEL_NONE, 0};

    std::vector<int32_t> pcmBC(size_t(auSamples) * 3, 8388608);
    uint8_t labelsB[3]{0, 1, 24};
    NspObject objB[1]{{202, 2}};
    NspEvent evB{};
    evB.id = 202;
    evB.flags = 1;
    evB.sample_pos = auSamples;
    evB.pos[0] = 1.0;
    evB.pos[1] = 1.0;
    evB.pos[2] = 0.5;
    evB.gain_db = -6.f;
    evB.ramp = 0;
    NspFrame frameB{pcmBC.data(), labelsB, objB, &evB, 0, 48000,
                    auSamples,    3,       1,    1,    0};
    NspFrameLoudness loudB{0.25f, auSamples, NSP_DIALOGUE_LEVEL_NONE, 0};

    uint8_t unknownC[3]{255, 255, 255};
    NspFrame frameC{pcmBC.data(), unknownC, nullptr, nullptr, 0, 48000,
                    auSamples,    3,        0,       0,       0};
    NspFrameLoudness loudC{1.0f, auSamples, NSP_DIALOGUE_LEVEL_NONE, 0};

    uint64_t before = allocations.load();
    uint32_t evCursorA = 0, evCursorB = 0, evCursorC = 0;
    uint64_t nonzero = 0;

    // Render A (samples 0..39) at gain 1.0.
    mix->beginCycle();
    assert(mix->prepare(frameA, 0, noFuture, resolve, fixed) == SpatialMixer::PrepareResult::Ready);
    assert(mix->render(frameA, 0, evCursorA, 0, auSamples, 0, nonzero, &loudA));
    mix->finishCycle();
    for (uint32_t i = 0; i < auSamples; i++) {
      assert(std::fabs(mix->routes[0].slot->buffer[i] - 1.0f) < 1e-6f);
      assert(std::fabs(mix->routes[1].slot->buffer[i] - 1.0f) < 1e-6f);
    }

    // Device recovery + clock jump past B (samples 40..79).
    mix->resetForDeviceRecovery();
    assert(mix->slotCount == 0 && mix->activeSlotCount() == 0);
    assert(mix->skipFrame(frameB, auSamples, evCursorB, &loudB));
    assert(evCursorB == 1);
    assert(mix->slotCount == 0 && mix->activeSlotCount() == 0);
    assert(!mix->routesValid && mix->mappedStart == UINT64_MAX);
    assert(mix->channels == 3);
    assert(mix->knownLabels[0] == 0 && mix->knownLabels[1] == 1 &&
           mix->knownLabels[2] == 24);
    assert(mix->knownIds[0] == UINT32_MAX && mix->knownIds[1] == UINT32_MAX &&
           mix->knownIds[2] == 202);

    // Resume Unknown-label C (samples 80..119) with 40-sample ramp to 1.0.
    mix->beginCycle();
    assert(mix->prepare(frameC, auSamples * 2, noFuture, resolve, fixed) == SpatialMixer::PrepareResult::Ready);
    assert(mix->routesValid && mix->activeSlotCount() == 3);
    assert(mix->render(frameC, auSamples * 2, evCursorC, 0, auSamples, 0,
                       nonzero, &loudC));
    mix->finishCycle();

    const double expectedObjGain = std::pow(10.0, -6.0 / 20.0);
    const std::array<float, 3> expectedWinPos{1.0f, 0.5f, -1.0f};
    assert(mix->routes[2].slot->positioned);
    assert(mix->routes[2].slot->position == expectedWinPos);
    for (uint32_t i = 0; i < auSamples; i++) {
      double expectedDrc = 0.25 + (1.0 - 0.25) * (double(i) / double(auSamples));
      assert(std::fabs(mix->routes[0].slot->buffer[i] - float(expectedDrc)) <
             1e-6f);
      assert(std::fabs(mix->routes[1].slot->buffer[i] - float(expectedDrc)) <
             1e-6f);
      assert(std::fabs(mix->routes[2].slot->buffer[i] -
                       float(expectedObjGain * expectedDrc)) < 1e-6f);
    }
    assert(allocations.load() == before);
  }

  // 2. Without device recovery (routesValid == true): dropping frames that
  //    change the declared layout must invalidate obsolete routes without
  //    binding audio objects, rebuild on Unknown C, and retire obsolete slots.
  {
    auto mix = std::make_unique<SpatialMixer>();
    Buffers buffers;
    auto prepareBuffer = [&](SpatialMixer::Slot &s) {
      s.buffer = buffers.data.data() + size_t(&s - mix->slots.data()) * 4096;
      memset(s.buffer, 0, auSamples * 4);
      if (!s.native)
        s.native = reinterpret_cast<void *>(uintptr_t(s.key));
    };
    auto resolve = [&](uint8_t lbl, uint32_t id) -> SpatialMixer::Slot * {
      auto *s = mix->slot(key(lbl, id), lbl == 24 || fallbackBeds, lbl);
      if (s && !s->buffer)
        prepareBuffer(*s);
      return s;
    };

    std::vector<int32_t> pcm(size_t(auSamples) * 2, 8388608);
    uint8_t labels[2]{0, 24};
    NspObject obj101[1]{{101, 1}};
    NspObject obj202[1]{{202, 1}};
    NspObject obj303[1]{{303, 1}};
    NspFrame frameA{pcm.data(), labels, obj101, nullptr, 0, 48000,
                    auSamples,  2,      1,      0,       0};
    NspFrame frameB1{pcm.data(), labels, obj202, nullptr, 0, 48000,
                     auSamples,  2,      1,      0,       0};
    NspFrame frameB2{pcm.data(), labels, obj303, nullptr, 0, 48000,
                     auSamples,  2,      1,      0,       0};
    uint8_t unknown[2]{255, 255};
    NspFrame frameC{pcm.data(), unknown, nullptr, nullptr, 0, 48000,
                    auSamples,  2,       0,       0,       0};

    uint64_t before = allocations.load();
    uint32_t ev = 0;
    uint64_t nonzero = 0;

    mix->beginCycle();
    assert(mix->prepare(frameA, 0, noFuture, resolve, fixed) == SpatialMixer::PrepareResult::Ready);
    assert(mix->routesValid && mix->activeSlotCount() == 2);
    assert(mix->render(frameA, 0, ev, 0, auSamples, 0, nonzero));
    mix->finishCycle();
    SpatialMixer::Slot *slot101 = mix->routes[1].slot;
    assert(slot101 != nullptr);

    // Next cycle: skip B1 (obj 202) and B2 (obj 303). Neither may bind slots,
    // and obsolete routes must be invalidated.
    mix->beginCycle();
    for (uint32_t i = 0; i < mix->slotCount; i++)
      if (mix->slots[i].inUse)
        prepareBuffer(mix->slots[i]);
    assert(mix->skipFrame(frameB1, auSamples, ev));
    assert(!mix->routesValid && mix->mappedStart == UINT64_MAX);
    assert(mix->routes[0].slot == nullptr && mix->routes[1].slot == nullptr);
    assert(mix->activeSlotCount() == 2);
    assert(mix->skipFrame(frameB2, auSamples * 2, ev));
    assert(!mix->routesValid && mix->activeSlotCount() == 2);
    assert(mix->knownIds[1] == 303);

    // Invalid dropped layout declaration must fail without mutating state.
    uint8_t invalidLabels[2]{30, 24};
    NspFrame invalidFrame{pcm.data(), invalidLabels, obj202, nullptr, 0, 48000,
                          auSamples,  2,             1,      0,       0};
    assert(!mix->skipFrame(invalidFrame, auSamples * 3, ev));
    assert(mix->knownLabels[0] == 0 && mix->knownIds[1] == 303);

    // Resume Unknown-label C: must rebuild routes for obj 303 and retire 101.
    assert(mix->prepare(frameC, auSamples * 3, noFuture, resolve, fixed) == SpatialMixer::PrepareResult::Ready);
    assert(mix->routesValid);
    assert(mix->routes[1].slot != nullptr && mix->routes[1].slot != slot101);
    assert(mix->routes[1].slot->key == key(24, 303));
    assert(mix->render(frameC, auSamples * 3, ev, 0, auSamples, 0, nonzero));
    mix->finishCycle();
    uint32_t retired = mix->retireInactive([](SpatialMixer::Slot &s) {
      assert(s.native != nullptr);
      s.native = nullptr;
    });
    assert(retired == 1 && mix->activeSlotCount() == 2);
    assert(allocations.load() == before);
  }

  // 3. Full 512-pose pressure across resetForDeviceRecovery() + skipFrame() +
  //    reversed-order prepare(): preserved bed and dynamic object poses from
  //    knownLabels/knownIds must survive eviction when routesValid == false
  //    and slot == -1, and Pass 1 must reserve them before Pass 2 allocates.
  {
    auto mix = std::make_unique<SpatialMixer>();
    Buffers buffers;
    auto prepareBuffer = [&](SpatialMixer::Slot &s) {
      s.buffer = buffers.data.data() + size_t(&s - mix->slots.data()) * 4096;
      memset(s.buffer, 0, auSamples * 4);
    };
    auto resolve = [&](uint8_t lbl, uint32_t id) -> SpatialMixer::Slot * {
      auto *s = mix->slot(key(lbl, id), lbl == 24 || fallbackBeds, lbl);
      if (s && !s->buffer)
        prepareBuffer(*s);
      return s;
    };

    const uint32_t bed1Id = NSP_BED_EVENT_ID_FLAG | 1u;
    std::vector<int32_t> pcm2(size_t(auSamples) * 2, 8388608);
    std::vector<int32_t> pcm3(size_t(auSamples) * 3, 8388608);
    uint8_t labels1[2]{24, 1};
    NspObject obj101[1]{{101u, 0}};
    NspEvent initEvents[2]{};
    initEvents[0].id = 101u;
    initEvents[0].flags = 1;
    initEvents[0].sample_pos = 0;
    initEvents[0].pos[0] = 1.0;
    initEvents[0].pos[1] = 1.0;
    initEvents[0].pos[2] = 0.5;
    initEvents[0].gain_db = -6.f;
    initEvents[1].id = bed1Id;
    initEvents[1].sample_pos = 0;
    initEvents[1].gain_db = -128.f;
    NspFrame frame1{pcm2.data(), labels1, obj101, initEvents, 0, 48000,
                    auSamples,   2,       1,      2,          0};

    std::vector<NspEvent> fillEvents(SpatialMixer::maxPoses - 2);
    for (uint32_t i = 0; i < SpatialMixer::maxPoses - 2; i++) {
      fillEvents[i] = NspEvent{};
      fillEvents[i].id = 5000u + i;
      fillEvents[i].sample_pos = auSamples;
      fillEvents[i].gain_db = 0.f;
    }
    NspFrame fillFrame{pcm2.data(),
                       labels1,
                       obj101,
                       fillEvents.data(),
                       0,
                       48000,
                       auSamples,
                       2,
                       1,
                       uint32_t(fillEvents.size()),
                       0};

    uint8_t unknown2[2]{255, 255};
    NspEvent skipEv{};
    skipEv.id = 0x5555u;
    skipEv.sample_pos = auSamples * 2;
    skipEv.gain_db = 0.f;
    NspFrame droppedFrame{pcm2.data(), unknown2, nullptr, &skipEv, 0, 48000,
                          auSamples,   2,        0,       1,       0};

    uint8_t labels3[3]{24, 1, 24};
    NspObject objs3[2]{{0x6666u, 0}, {101u, 2}};
    NspFrame resumeFrame{pcm3.data(), labels3, objs3, nullptr, 0, 48000,
                         auSamples,   3,       2,     0,       0};

    uint32_t ev = 0;
    uint64_t nonzero = 0;
    // Cycle 1: establish obj 101 (-6 dB) and muted bed 1 (-128 dB).
    mix->beginCycle();
    assert(mix->prepare(frame1, 0, noFuture, resolve, fixed) == SpatialMixer::PrepareResult::Ready);
    assert(mix->render(frame1, 0, ev, 0, auSamples, 0, nonzero));
    mix->finishCycle();
    // Cycle 2: fill the remaining 510 pose entries without rendering frame1 so
    // obj 101 and bed 1 remain the oldest poses (lastActiveCycle == 1).
    mix->beginCycle();
    ev = 0;
    assert(mix->apply(fillFrame, ev, auSamples));
    mix->finishCycle();
    assert(mix->activePoseCount() == SpatialMixer::maxPoses);

    uint64_t before = allocations.load();
    // Device recovery clears routes and resets all pose->slot to -1.
    mix->resetForDeviceRecovery();
    assert(!mix->routesValid);
    mix->beginCycle();
    ev = 0;
    assert(mix->skipFrame(droppedFrame, auSamples * 2, ev));
    assert(mix->findPose(0x5555u) != nullptr);
    assert(mix->findPose(101u) != nullptr);
    assert(mix->findPose(bed1Id) != nullptr);
    assert(mix->findPose(bed1Id)->value.gain == 0.0);

    // Prepare reversed/expanded layout: new object 0x6666 on ch0 before
    // existing muted bed 1 on ch1 and existing obj 101 on ch2.
    assert(mix->prepare(resumeFrame, auSamples * 3, noFuture, resolve, fixed) == SpatialMixer::PrepareResult::Ready);
    assert(mix->routes[0].pose != nullptr &&
           mix->routes[0].pose->id == 0x6666u);
    assert(mix->routes[1].pose != nullptr && mix->routes[1].pose->id == bed1Id);
    assert(mix->routes[1].pose->value.gain == 0.0);
    assert(mix->routes[2].pose != nullptr && mix->routes[2].pose->id == 101u);
    ev = 0;
    nonzero = 0;
    assert(mix->render(resumeFrame, auSamples * 3, ev, 0, auSamples, 0,
                       nonzero));
    mix->finishCycle();
    assert(allocations.load() == before);

    const double expectedObjGain = std::pow(10.0, -6.0 / 20.0);
    const std::array<float, 3> expectedWinPos{1.0f, 0.5f, -1.0f};
    assert(mix->routes[2].slot->positioned);
    assert(mix->routes[2].slot->position == expectedWinPos);
    for (uint32_t i = 0; i < auSamples; i++) {
      assert(std::fabs(mix->routes[0].slot->buffer[i] - 1.0f) < 1e-6f);
      assert(mix->routes[1].slot->buffer[i] == 0.f);
      assert(std::fabs(mix->routes[2].slot->buffer[i] -
                       float(expectedObjGain)) < 1e-6f);
    }
  }

  // 4. Full 512-pose pressure when skipFrame() invalidates routes on a layout
  //    change (without device recovery): retained bed 0 must stay protected
  //    from eviction during skipFrame()'s apply() and subsequent Unknown
  //    prepare(), while dropped bed 1 becomes reclaimable.
  {
    auto mix = std::make_unique<SpatialMixer>();
    Buffers buffers;
    auto prepareBuffer = [&](SpatialMixer::Slot &s) {
      s.buffer = buffers.data.data() + size_t(&s - mix->slots.data()) * 4096;
      memset(s.buffer, 0, auSamples * 4);
    };
    auto resolve = [&](uint8_t lbl, uint32_t id) -> SpatialMixer::Slot * {
      auto *s = mix->slot(key(lbl, id), lbl == 24 || fallbackBeds, lbl);
      if (s && !s->buffer)
        prepareBuffer(*s);
      return s;
    };

    const uint32_t bed0Id = NSP_BED_EVENT_ID_FLAG | 0u;
    const uint32_t bed1Id = NSP_BED_EVENT_ID_FLAG | 1u;
    std::vector<int32_t> pcm2(size_t(auSamples) * 2, 8388608);
    uint8_t twoBeds[2]{0, 1};
    NspEvent muteBed0{};
    muteBed0.id = bed0Id;
    muteBed0.sample_pos = 0;
    muteBed0.gain_db = -128.f;
    NspFrame frame1{pcm2.data(), twoBeds, nullptr, &muteBed0, 0, 48000,
                    auSamples,   2,       0,       1,         0};

    std::vector<NspEvent> fillEvents(SpatialMixer::maxPoses - 2);
    for (uint32_t i = 0; i < SpatialMixer::maxPoses - 2; i++) {
      fillEvents[i] = NspEvent{};
      fillEvents[i].id = 6000u + i;
      fillEvents[i].sample_pos = auSamples;
      fillEvents[i].gain_db = 0.f;
    }
    NspFrame fillFrame{pcm2.data(),
                       twoBeds,
                       nullptr,
                       fillEvents.data(),
                       0,
                       48000,
                       auSamples,
                       2,
                       0,
                       uint32_t(fillEvents.size()),
                       0};

    uint8_t changedLabels[2]{0, 24};
    NspObject obj202[1]{{202u, 1}};
    NspEvent newEv{};
    newEv.id = 0x7777u;
    newEv.sample_pos = auSamples * 2;
    newEv.gain_db = 0.f;
    NspFrame droppedChanged{pcm2.data(), changedLabels, obj202, &newEv, 0,
                            48000,       auSamples,     2,      1,      1,
                            0};
    uint8_t unknown2[2]{255, 255};
    NspFrame unknownC{pcm2.data(), unknown2, nullptr, nullptr, 0, 48000,
                      auSamples,   2,        0,       0,       0};

    uint32_t ev = 0;
    uint64_t nonzero = 0;
    mix->beginCycle();
    assert(mix->prepare(frame1, 0, noFuture, resolve, fixed) == SpatialMixer::PrepareResult::Ready);
    assert(mix->render(frame1, 0, ev, 0, auSamples, 0, nonzero));
    mix->finishCycle();
    mix->beginCycle();
    ev = 0;
    assert(mix->apply(fillFrame, ev, auSamples));
    mix->finishCycle();
    assert(mix->activePoseCount() == SpatialMixer::maxPoses);

    uint64_t before = allocations.load();
    mix->beginCycle();
    for (uint32_t i = 0; i < mix->slotCount; i++)
      if (mix->slots[i].inUse)
        prepareBuffer(mix->slots[i]);
    ev = 0;
    assert(mix->skipFrame(droppedChanged, auSamples * 2, ev));
    assert(!mix->routesValid);
    assert(mix->findPose(0x7777u) != nullptr);
    assert(mix->findPose(bed0Id) != nullptr);
    assert(mix->findPose(bed0Id)->value.gain == 0.0);
    assert(mix->findPose(bed1Id) == nullptr);

    assert(mix->prepare(unknownC, auSamples * 3, noFuture, resolve, fixed) == SpatialMixer::PrepareResult::Ready);
    assert(mix->routes[0].pose != nullptr && mix->routes[0].pose->id == bed0Id);
    assert(mix->routes[0].pose->value.gain == 0.0);
    assert(mix->routes[1].pose != nullptr && mix->routes[1].pose->id == 202u);
    ev = 0;
    nonzero = 0;
    assert(mix->render(unknownC, auSamples * 3, ev, 0, auSamples, 0, nonzero));
    mix->finishCycle();
    assert(allocations.load() == before);
    for (uint32_t i = 0; i < auSamples; i++) {
      assert(mix->routes[0].slot->buffer[i] == 0.f);
      assert(std::fabs(mix->routes[1].slot->buffer[i] - 1.0f) < 1e-6f);
    }
  }

  puts("{\"case\":\"dropped-frame-state-continuity\",\"kernelHeapAllocations\":0,"
       "\"passed\":true}");
}
static void statefulEventDrivenDrcRampsTest() {
  constexpr int32_t kFullScale = 8388608;
  auto noFuture = [](size_t, NspFrame &) { return false; };

  // 1. TrueHD 16-AU (-6.02 dB / 0.5 over 640 samples) and 128-AU (-24.08 dB /
  //    0.0625 over 5120 samples) ramps reach target within 0.05 dB at nominal
  //    completion, both via event+hold frames and via idempotent applyDrc with
  //    repeated sticky loudness scalars.
  struct TrueHdRampCase {
    uint32_t aus;
    float targetGain;
    double targetDb;
  };
  for (const auto &tc : {TrueHdRampCase{16u, 0.5f, -6.0205999},
                         TrueHdRampCase{128u, 0.0625f, -24.0823997}}) {
    for (bool useEventsAndHold : {true, false}) {
      constexpr uint32_t auSamples = 40;
      const uint32_t rampSamples = tc.aus * auSamples;
      auto mix = std::make_unique<SpatialMixer>();
      mix->drcEnabled = true;
      Buffers buffers;
      auto prepareBuffer = [&](SpatialMixer::Slot &s) {
        s.buffer = buffers.data.data() + size_t(&s - mix->slots.data()) * 4096;
        memset(s.buffer, 0, auSamples * 4);
      };
      auto resolve = [&](uint8_t lbl, uint32_t id) -> SpatialMixer::Slot * {
        auto *s = mix->slot(key(lbl, id), false, lbl);
        if (s && !s->buffer)
          prepareBuffer(*s);
        return s;
      };
      std::vector<int32_t> pcm(auSamples, kFullScale);
      uint8_t labels[1]{0};
      NspFrame frame{pcm.data(), labels, nullptr, nullptr, 0, 48000,
                     auSamples,  1,      0,       0,       0};
      NspDrcEvent triggerEv{0u, tc.targetGain, rampSamples};
      NspFrameLoudness triggerLoud{tc.targetGain, rampSamples,
                                   NSP_DIALOGUE_LEVEL_NONE, 0};
      NspFrameLoudness holdLoud{tc.targetGain, 0u, NSP_DIALOGUE_LEVEL_NONE,
                                NSP_LOUDNESS_FLAG_DRC_HOLD};
      NspFrameLoudness stickyLoud{tc.targetGain, rampSamples,
                                  NSP_DIALOGUE_LEVEL_NONE, 0};

      uint64_t before = allocations.load();
      uint64_t nonzero = 0;
      // Render tc.aus + 1 AUs so sample `rampSamples` (first sample of AU tc.aus)
      // is observed directly.
      float gainAtCompletion = 0.f;
      for (uint32_t au = 0; au <= tc.aus; au++) {
        uint64_t start = uint64_t(au) * auSamples;
        uint32_t ev = 0;
        mix->beginCycle();
        for (uint32_t i = 0; i < mix->slotCount; i++)
          if (mix->slots[i].inUse)
            prepareBuffer(mix->slots[i]);
        assert(mix->prepare(frame, start, noFuture, resolve, fixed) ==
               SpatialMixer::PrepareResult::Ready);
        if (useEventsAndHold) {
          const NspDrcEvent *evPtr = (au == 0) ? &triggerEv : nullptr;
          uint32_t evCount = (au == 0) ? 1u : 0u;
          const NspFrameLoudness *loud = (au == 0) ? &triggerLoud : &holdLoud;
          assert(mix->render(frame, start, ev, 0, auSamples, 0, nonzero, loud,
                             evPtr, evCount));
        } else {
          assert(mix->render(frame, start, ev, 0, auSamples, 0, nonzero,
                             &stickyLoud));
        }
        mix->finishCycle();
        if (au == tc.aus)
          gainAtCompletion = mix->routes[0].slot->buffer[0];
      }
      assert(allocations.load() == before);
      double actualDb = 20.0 * std::log10(double(gainAtCompletion));
      assert(std::fabs(actualDb - tc.targetDb) < 0.05);
      assert(std::fabs(gainAtCompletion - tc.targetGain) < 1e-6f);
    }
  }

  // 2. E-AC-3 transition from -12.04 dB (0.25) to unity 1.0 ramps smoothly
  //    across the release duration (256 samples Standard, 1536 samples Heavy)
  //    with zero single-sample step discontinuities above normal ramp slope.
  for (uint32_t releaseRamp : {256u, 1536u}) {
    constexpr uint32_t frameSamples = 1536;
    auto mix = std::make_unique<SpatialMixer>();
    mix->drcEnabled = true;
    Buffers buffers;
    auto prepareBuffer = [&](SpatialMixer::Slot &s) {
      s.buffer = buffers.data.data() + size_t(&s - mix->slots.data()) * 4096;
      memset(s.buffer, 0, frameSamples * 4);
    };
    auto resolve = [&](uint8_t lbl, uint32_t id) -> SpatialMixer::Slot * {
      auto *s = mix->slot(key(lbl, id), false, lbl);
      if (s && !s->buffer)
        prepareBuffer(*s);
      return s;
    };
    std::vector<int32_t> pcm(frameSamples, kFullScale);
    uint8_t labels[1]{0};
    NspFrame frame{pcm.data(),   labels, nullptr, nullptr, 0, 48000,
                   frameSamples, 1,      0,       0,       0};
    NspDrcEvent compressEv{0u, 0.25f, 256u};
    NspDrcEvent releaseEv{frameSamples, 1.0f, releaseRamp};
    NspFrameLoudness compressLoud{0.25f, 256u, NSP_DIALOGUE_LEVEL_NONE, 0};
    NspFrameLoudness releaseLoud{1.0f, releaseRamp, NSP_DIALOGUE_LEVEL_NONE, 0};

    uint64_t before = allocations.load();
    uint64_t nonzero = 0;
    uint32_t ev0 = 0, ev1 = 0;

    mix->beginCycle();
    assert(mix->prepare(frame, 0, noFuture, resolve, fixed) ==
           SpatialMixer::PrepareResult::Ready);
    assert(mix->render(frame, 0, ev0, 0, frameSamples, 0, nonzero,
                       &compressLoud, &compressEv, 1));
    mix->finishCycle();
    float prevSample = mix->routes[0].slot->buffer[frameSamples - 1];
    assert(std::fabs(prevSample - 0.25f) < 1e-6f);

    mix->beginCycle();
    for (uint32_t i = 0; i < mix->slotCount; i++)
      if (mix->slots[i].inUse)
        prepareBuffer(mix->slots[i]);
    assert(mix->prepare(frame, frameSamples, noFuture, resolve, fixed) ==
           SpatialMixer::PrepareResult::Ready);
    assert(mix->render(frame, frameSamples, ev1, 0, frameSamples, 0, nonzero,
                       &releaseLoud, &releaseEv, 1));
    mix->finishCycle();
    assert(allocations.load() == before);

    const double maxSlope = (1.0 - 0.25) / double(releaseRamp);
    const float *out = mix->routes[0].slot->buffer;
    assert(std::fabs(out[0] - 0.25f) < 1e-6f);
    for (uint32_t i = 0; i < frameSamples; i++) {
      double step = std::fabs(double(out[i]) - double(prevSample));
      assert(step <= maxSlope + 1e-5);
      prevSample = out[i];
    }
    assert(std::fabs(out[releaseRamp - 1] -
                     float(0.25 + 0.75 * double(releaseRamp - 1) /
                                      double(releaseRamp))) < 1e-6f);
    if (releaseRamp < frameSamples)
      assert(std::fabs(out[releaseRamp] - 1.0f) < 1e-6f);
  }

  // 3. E-AC-3 frame with 6 distinct DRC words in blocks 0..5 produces six
  //    sequential 256-sample gain ramps, verified differentially against
  //    Reference across aligned and unaligned render periods, and bit-identical
  //    when drcEnabled is false.
  {
    constexpr uint32_t frameSamples = 1536;
    const float blockGains[6] = {0.5f, 0.25f, 0.75f, 0.125f, 0.625f, 1.0f};
    std::vector<int32_t> pcm(frameSamples * 2, kFullScale);
    std::vector<uint8_t> labels{0, 1};
    std::vector<NspDrcEvent> drcEvents(6);
    for (uint32_t b = 0; b < 6; b++)
      drcEvents[b] = {uint64_t(b) * 256u, blockGains[b], 256u};
    Frame f0{};
    f0.start = 0;
    f0.view = {pcm.data(),   labels.data(), nullptr, nullptr, 0, 48000,
               frameSamples, 2,             0,       0,       0};
    f0.loudness = {blockGains[5], 256u, -24, 0};
    f0.drcEvents = drcEvents.data();
    f0.drcEventCount = uint32_t(drcEvents.size());
    std::vector<Frame> frames{f0};

    for (uint32_t period : {64u, 256u, 480u, 1536u})
      differential(frames, period, "eac3-six-block-drc", true);
    differential(frames, 480u, "eac3-six-block-drc-disabled", false);

    // Direct sample-by-sample ramp verification across all 6 blocks.
    auto mix = std::make_unique<SpatialMixer>();
    mix->drcEnabled = true;
    Buffers buffers;
    auto prepareBuffer = [&](SpatialMixer::Slot &s) {
      s.buffer = buffers.data.data() + size_t(&s - mix->slots.data()) * 4096;
      memset(s.buffer, 0, frameSamples * 4);
    };
    auto resolve = [&](uint8_t lbl, uint32_t id) -> SpatialMixer::Slot * {
      auto *s = mix->slot(key(lbl, id), false, lbl);
      if (s && !s->buffer)
        prepareBuffer(*s);
      return s;
    };
    uint64_t before = allocations.load();
    uint32_t ev = 0;
    uint64_t nonzero = 0;
    mix->beginCycle();
    assert(mix->prepare(f0.view, 0, noFuture, resolve, fixed) ==
           SpatialMixer::PrepareResult::Ready);
    assert(mix->render(f0.view, 0, ev, 0, frameSamples, 0, nonzero,
                       &f0.loudness, f0.drcEvents, f0.drcEventCount));
    mix->finishCycle();
    assert(allocations.load() == before);
    double prevTarget = 1.0;
    for (uint32_t b = 0; b < 6; b++) {
      double target = blockGains[b];
      for (uint32_t i = 0; i < 256; i++) {
        double expected = prevTarget + (target - prevTarget) * (double(i) / 256.0);
        float actual = mix->routes[0].slot->buffer[b * 256 + i];
        assert(std::fabs(actual - float(expected)) < 1e-6f);
      }
      prevTarget = target;
    }
  }

  // 4. NSP_FRAME_FLAG_NEW_SEGMENT during an active ramp resets DRC state
  //    cleanly to unity without carrying stale gain across segments.
  {
    constexpr uint32_t auSamples = 40;
    auto mix = std::make_unique<SpatialMixer>();
    mix->drcEnabled = true;
    Buffers buffers;
    auto prepareBuffer = [&](SpatialMixer::Slot &s) {
      s.buffer = buffers.data.data() + size_t(&s - mix->slots.data()) * 4096;
      memset(s.buffer, 0, auSamples * 4);
    };
    auto resolve = [&](uint8_t lbl, uint32_t id) -> SpatialMixer::Slot * {
      auto *s = mix->slot(key(lbl, id), false, lbl);
      if (s && !s->buffer)
        prepareBuffer(*s);
      return s;
    };
    std::vector<int32_t> pcm(auSamples, kFullScale);
    uint8_t labels[1]{0};
    NspFrame seg0{pcm.data(), labels, nullptr, nullptr, 0, 48000,
                  auSamples,  1,      0,       0,       0};
    NspFrame seg1{pcm.data(), labels, nullptr, nullptr, 0,
                  48000,      auSamples, 1,    0,       0,
                  NSP_FRAME_FLAG_NEW_SEGMENT};
    NspDrcEvent rampEv{0u, 0.25f, 640u};
    NspFrameLoudness rampLoud{0.25f, 640u, NSP_DIALOGUE_LEVEL_NONE, 0};
    NspFrameLoudness unityLoud{1.0f, 0u, NSP_DIALOGUE_LEVEL_NONE, 0};

    uint64_t before = allocations.load();
    uint32_t ev0 = 0, ev1 = 0;
    uint64_t nonzero = 0;

    mix->beginCycle();
    assert(mix->prepare(seg0, 0, noFuture, resolve, fixed) ==
           SpatialMixer::PrepareResult::Ready);
    assert(mix->render(seg0, 0, ev0, 0, auSamples, 0, nonzero, &rampLoud,
                       &rampEv, 1));
    mix->finishCycle();
    assert(mix->drcGainAt(auSamples) < 0.99);

    mix->beginCycle();
    for (uint32_t i = 0; i < mix->slotCount; i++)
      if (mix->slots[i].inUse)
        prepareBuffer(mix->slots[i]);
    assert(mix->prepare(seg1, auSamples, noFuture, resolve, fixed) ==
           SpatialMixer::PrepareResult::Ready);
    assert(mix->render(seg1, auSamples, ev1, 0, auSamples, 0, nonzero,
                       &unityLoud));
    mix->finishCycle();
    assert(allocations.load() == before);
    for (uint32_t i = 0; i < auSamples; i++)
      assert(std::fabs(mix->routes[0].slot->buffer[i] - 1.0f) < 1e-6f);
  }

  puts("{\"case\":\"stateful-event-driven-drc-ramps\",\"kernelHeapAllocations\":0,"
       "\"passed\":true}");
}
static void segmentAndBedPoseResetTest() {
  constexpr uint32_t samples = 40;
  std::vector<int32_t> pcm(size_t(2) * samples, 4194304); // 0.50f on all chs
  auto noFuture = [](size_t, NspFrame &) { return false; };

  auto makePrepare = [&](SpatialMixer &mix, Buffers &buffers) {
    return [&](SpatialMixer::Slot &s) {
      s.buffer = buffers.data.data() + size_t(&s - mix.slots.data()) * 4096;
      memset(s.buffer, 0, samples * 4);
    };
  };

  // 1. Atmos-to-stereo NEW_SEGMENT bed mute reset: muted LFE on ch0 must not
  //    silence L on ch0 in the following NEW_SEGMENT stereo frame.
  {
    auto mix = std::make_unique<SpatialMixer>();
    Buffers buffers;
    auto prepareBuffer = makePrepare(*mix, buffers);
    auto resolve = [&](uint8_t lbl, uint32_t id) -> SpatialMixer::Slot * {
      auto *s = mix->slot(key(lbl, id), lbl == 24, lbl);
      if (s && !s->buffer)
        prepareBuffer(*s);
      return s;
    };
    uint8_t atmosLabels[2]{3, 1}; // LFE, R
    uint8_t stereoLabels[2]{0, 1}; // L, R
    NspEvent muteLfe{};
    muteLfe.id = NSP_BED_EVENT_ID_FLAG | 0u;
    muteLfe.sample_pos = 0;
    muteLfe.gain_db = -128.f;
    NspFrame f0{pcm.data(), atmosLabels, nullptr, &muteLfe, 0, 48000,
                samples,    2,           0,       1,        0};
    NspFrame f1{pcm.data(),
                stereoLabels,
                nullptr,
                nullptr,
                0,
                48000,
                samples,
                2,
                0,
                0,
                NSP_FRAME_FLAG_NEW_SEGMENT};

    uint64_t before = allocations.load();
    uint32_t ev = 0;
    uint64_t nonzero = 0;
    mix->beginCycle();
    assert(mix->prepare(f0, 0, noFuture, resolve, fixed) == SpatialMixer::PrepareResult::Ready);
    assert(mix->render(f0, 0, ev, 0, samples, 0, nonzero));
    mix->finishCycle();
    auto *lfeSlot = mix->slot(key(3, UINT32_MAX), false, 3);
    assert(lfeSlot && lfeSlot->buffer[0] == 0.f);

    mix->beginCycle();
    for (uint32_t i = 0; i < mix->slotCount; i++)
      if (mix->slots[i].inUse)
        prepareBuffer(mix->slots[i]);
    ev = 0;
    assert(mix->prepare(f1, samples, noFuture, resolve, fixed) == SpatialMixer::PrepareResult::Ready);
    assert(mix->render(f1, samples, ev, 0, samples, 0, nonzero));
    mix->finishCycle();
    auto *leftSlot = mix->slot(key(0, UINT32_MAX), false, 0);
    auto *rightSlot = mix->slot(key(1, UINT32_MAX), false, 1);
    assert(leftSlot && rightSlot);
    for (uint32_t i = 0; i < samples; i++) {
      assert(std::fabs(leftSlot->buffer[i] - 0.50f) < 1e-6f);
      assert(std::fabs(rightSlot->buffer[i] - 0.50f) < 1e-6f);
    }
    assert(allocations.load() == before);
  }

  // 2. NEW_SEGMENT object #10 mute reset: muted object #10 must reset to unity
  //    in a new segment, and a moving object rendered earlier in the same cycle
  //    must still flush its final position before poses are cleared.
  {
    auto mix = std::make_unique<SpatialMixer>();
    Buffers buffers;
    auto prepareBuffer = makePrepare(*mix, buffers);
    auto resolve = [&](uint8_t lbl, uint32_t id) -> SpatialMixer::Slot * {
      auto *s = mix->slot(key(lbl, id), lbl == 24, lbl);
      if (s && !s->buffer)
        prepareBuffer(*s);
      return s;
    };
    uint8_t objLabels[2]{0, 24};
    NspObject obj10{10u, 1};
    NspEvent muteObj{};
    muteObj.id = 10u;
    muteObj.flags = 1;
    muteObj.sample_pos = 0;
    muteObj.pos[0] = 0.5;
    muteObj.pos[1] = 1.0;
    muteObj.pos[2] = 0.25;
    muteObj.gain_db = -128.f;
    NspFrame f0{pcm.data(), objLabels, &obj10, &muteObj, 0, 48000,
                samples,    2,         1,      1,        0};
    NspFrame f1{pcm.data(),
                objLabels,
                &obj10,
                nullptr,
                0,
                48000,
                samples,
                2,
                1,
                0,
                NSP_FRAME_FLAG_NEW_SEGMENT};

    uint64_t before = allocations.load();
    uint32_t ev = 0;
    uint64_t nonzero = 0;
    mix->beginCycle();
    assert(mix->prepare(f0, 0, noFuture, resolve, fixed) == SpatialMixer::PrepareResult::Ready);
    assert(mix->render(f0, 0, ev, 0, samples, 0, nonzero));
    auto *objSlot = mix->slot(key(24, 10u), true, 24);
    assert(objSlot && objSlot->positionPending);
    assert(objSlot->buffer[0] == 0.f);
    // Prepare NEW_SEGMENT in the same cycle before finishCycle().
    assert(mix->prepare(f1, samples, noFuture, resolve, fixed) == SpatialMixer::PrepareResult::Ready);
    // Prior-segment pending position must have been flushed cleanly.
    const std::array<float, 3> expectedPriorPos{0.5f, 0.25f, -1.0f};
    assert(objSlot->position == expectedPriorPos);
    assert(!objSlot->positionPending);
    prepareBuffer(*objSlot);
    ev = 0;
    assert(mix->render(f1, samples, ev, 0, samples, 0, nonzero));
    mix->finishCycle();
    for (uint32_t i = 0; i < samples; i++)
      assert(std::fabs(objSlot->buffer[i] - 0.50f) < 1e-6f);
    assert(allocations.load() == before);
  }

  // 3. Identical-layout NEW_SEGMENT gain reset: -12 dB bed attenuation on
  //    [L, R] must reset to unity when the next NEW_SEGMENT also has [L, R].
  {
    auto mix = std::make_unique<SpatialMixer>();
    Buffers buffers;
    auto prepareBuffer = makePrepare(*mix, buffers);
    auto resolve = [&](uint8_t lbl, uint32_t id) -> SpatialMixer::Slot * {
      auto *s = mix->slot(key(lbl, id), lbl == 24, lbl);
      if (s && !s->buffer)
        prepareBuffer(*s);
      return s;
    };
    uint8_t stereoLabels[2]{0, 1};
    NspEvent attenL{};
    attenL.id = NSP_BED_EVENT_ID_FLAG | 0u;
    attenL.sample_pos = 0;
    attenL.gain_db = -12.f;
    NspFrame f0{pcm.data(), stereoLabels, nullptr, &attenL, 0, 48000,
                samples,    2,            0,       1,       0};
    NspFrame f1{pcm.data(),
                stereoLabels,
                nullptr,
                nullptr,
                0,
                48000,
                samples,
                2,
                0,
                0,
                NSP_FRAME_FLAG_NEW_SEGMENT};

    uint64_t before = allocations.load();
    uint32_t ev = 0;
    uint64_t nonzero = 0;
    mix->beginCycle();
    assert(mix->prepare(f0, 0, noFuture, resolve, fixed) == SpatialMixer::PrepareResult::Ready);
    assert(mix->render(f0, 0, ev, 0, samples, 0, nonzero));
    mix->finishCycle();
    auto *leftSlot = mix->slot(key(0, UINT32_MAX), false, 0);
    assert(leftSlot);
    const float expectedAtten = float(0.5 * std::pow(10.0, -12.0 / 20.0));
    assert(std::fabs(leftSlot->buffer[0] - expectedAtten) < 1e-5f);

    const uint64_t buildsBefore = mix->routeBuilds;
    mix->beginCycle();
    for (uint32_t i = 0; i < mix->slotCount; i++)
      if (mix->slots[i].inUse)
        prepareBuffer(mix->slots[i]);
    ev = 0;
    assert(mix->prepare(f1, samples, noFuture, resolve, fixed) == SpatialMixer::PrepareResult::Ready);
    assert(mix->routeBuilds == buildsBefore + 1);
    assert(mix->render(f1, samples, ev, 0, samples, 0, nonzero));
    mix->finishCycle();
    for (uint32_t i = 0; i < samples; i++)
      assert(std::fabs(leftSlot->buffer[i] - 0.50f) < 1e-6f);
    assert(allocations.load() == before);
  }

  // 4. Within-segment bed label reassignment (via prepare() and skipFrame()):
  //    [LFE (muted), R (-6 dB)] -> [L, R] resets ch0 to unity while keeping
  //    unchanged R on ch1 at -6 dB.
  for (bool viaSkipFrame : {false, true}) {
    auto mix = std::make_unique<SpatialMixer>();
    Buffers buffers;
    auto prepareBuffer = makePrepare(*mix, buffers);
    auto resolve = [&](uint8_t lbl, uint32_t id) -> SpatialMixer::Slot * {
      auto *s = mix->slot(key(lbl, id), lbl == 24, lbl);
      if (s && !s->buffer)
        prepareBuffer(*s);
      return s;
    };
    uint8_t lfeR[2]{3, 1};
    uint8_t lr[2]{0, 1};
    uint8_t unknown[2]{255, 255};
    NspEvent initEv[2]{};
    initEv[0].id = NSP_BED_EVENT_ID_FLAG | 0u;
    initEv[0].sample_pos = 0;
    initEv[0].gain_db = -128.f;
    initEv[1].id = NSP_BED_EVENT_ID_FLAG | 1u;
    initEv[1].sample_pos = 0;
    initEv[1].gain_db = -6.f;
    NspFrame f0{pcm.data(), lfeR, nullptr, initEv, 0, 48000,
                samples,    2,    0,       2,      0};
    NspFrame f1{pcm.data(), lr, nullptr, nullptr, 0, 48000,
                samples,    2,  0,       0,       0};
    NspFrame f2{pcm.data(), unknown, nullptr, nullptr, 0, 48000,
                samples,    2,       0,       0,       0};

    uint64_t before = allocations.load();
    uint32_t ev = 0;
    uint64_t nonzero = 0;
    mix->beginCycle();
    assert(mix->prepare(f0, 0, noFuture, resolve, fixed) == SpatialMixer::PrepareResult::Ready);
    assert(mix->render(f0, 0, ev, 0, samples, 0, nonzero));
    mix->finishCycle();

    const float expectedR = float(0.5 * std::pow(10.0, -6.0 / 20.0));
    mix->beginCycle();
    for (uint32_t i = 0; i < mix->slotCount; i++)
      if (mix->slots[i].inUse)
        prepareBuffer(mix->slots[i]);
    if (viaSkipFrame) {
      ev = 0;
      assert(mix->skipFrame(f1, samples, ev, nullptr, false));
      assert(mix->findPose(NSP_BED_EVENT_ID_FLAG | 0u) == nullptr);
      assert(mix->findPose(NSP_BED_EVENT_ID_FLAG | 1u) != nullptr);
      assert(mix->prepare(f2, samples * 2, noFuture, resolve, fixed) == SpatialMixer::PrepareResult::Ready);
      ev = 0;
      assert(mix->render(f2, samples * 2, ev, 0, samples, 0, nonzero));
    } else {
      assert(mix->prepare(f1, samples, noFuture, resolve, fixed) == SpatialMixer::PrepareResult::Ready);
      ev = 0;
      assert(mix->render(f1, samples, ev, 0, samples, 0, nonzero));
    }
    mix->finishCycle();
    auto *leftSlot = mix->slot(key(0, UINT32_MAX), false, 0);
    auto *rightSlot = mix->slot(key(1, UINT32_MAX), false, 1);
    assert(leftSlot && rightSlot);
    for (uint32_t i = 0; i < samples; i++) {
      assert(std::fabs(leftSlot->buffer[i] - 0.50f) < 1e-6f);
      assert(std::fabs(rightSlot->buffer[i] - expectedR) < 1e-5f);
    }
    assert(allocations.load() == before);
  }

  // 5. Skipped NEW_SEGMENT openers with new-segment events: prior-segment
  //    mutes are cleared while the new segment's own events are preserved
  //    (tested for both unknown-label and complete-label skipped openers).
  for (bool unknownOpener : {true, false}) {
    auto mix = std::make_unique<SpatialMixer>();
    Buffers buffers;
    auto prepareBuffer = makePrepare(*mix, buffers);
    auto resolve = [&](uint8_t lbl, uint32_t id) -> SpatialMixer::Slot * {
      auto *s = mix->slot(key(lbl, id), lbl == 24, lbl);
      if (s && !s->buffer)
        prepareBuffer(*s);
      return s;
    };
    uint8_t seg1Labels[2]{3, 24}; // LFE, Obj #10
    uint8_t seg2Labels[2]{0, 24}; // L, Obj #10
    uint8_t unknown[2]{255, 255};
    NspObject obj10{10u, 1};
    NspEvent seg1Mutes[2]{};
    seg1Mutes[0].id = NSP_BED_EVENT_ID_FLAG | 0u;
    seg1Mutes[0].sample_pos = 0;
    seg1Mutes[0].gain_db = -128.f;
    seg1Mutes[1].id = 10u;
    seg1Mutes[1].flags = 1;
    seg1Mutes[1].sample_pos = 0;
    seg1Mutes[1].gain_db = -128.f;
    NspFrame f0{pcm.data(), seg1Labels, &obj10, seg1Mutes, 0, 48000,
                samples,    2,          1,      2,         0};

    NspEvent seg2Ev{};
    seg2Ev.id = NSP_BED_EVENT_ID_FLAG | 0u;
    seg2Ev.sample_pos = samples;
    seg2Ev.gain_db = -6.f;
    NspFrame skippedOpener{pcm.data(),
                           unknownOpener ? unknown : seg2Labels,
                           unknownOpener ? nullptr : &obj10,
                           &seg2Ev,
                           0,
                           48000,
                           samples,
                           2,
                           unknownOpener ? 0u : 1u,
                           1,
                           NSP_FRAME_FLAG_NEW_SEGMENT};
    NspFrame seg2Frame{pcm.data(), seg2Labels, &obj10, nullptr, 0, 48000,
                       samples,    2,          1,      0,       0};

    uint64_t before = allocations.load();
    uint32_t ev = 0;
    uint64_t nonzero = 0;
    mix->beginCycle();
    assert(mix->prepare(f0, 0, noFuture, resolve, fixed) == SpatialMixer::PrepareResult::Ready);
    assert(mix->render(f0, 0, ev, 0, samples, 0, nonzero));
    mix->finishCycle();

    ev = 0;
    assert(mix->skipFrame(skippedOpener, samples, ev, nullptr, false));
    // Prior-segment Obj #10 mute must be gone; new-segment bed ch0 -6 dB kept.
    assert(mix->findPose(10u) == nullptr);
    assert(mix->findPose(NSP_BED_EVENT_ID_FLAG | 0u) != nullptr);

    mix->beginCycle();
    for (uint32_t i = 0; i < mix->slotCount; i++)
      if (mix->slots[i].inUse)
        prepareBuffer(mix->slots[i]);
    assert(mix->prepare(seg2Frame, samples * 2, noFuture, resolve, fixed) == SpatialMixer::PrepareResult::Ready);
    ev = 0;
    assert(mix->render(seg2Frame, samples * 2, ev, 0, samples, 0, nonzero));
    mix->finishCycle();
    auto *leftSlot = mix->slot(key(0, UINT32_MAX), false, 0);
    auto *objSlot = mix->slot(key(24, 10u), true, 24);
    assert(leftSlot && objSlot);
    const float expectedL = float(0.5 * std::pow(10.0, -6.0 / 20.0));
    for (uint32_t i = 0; i < samples; i++) {
      assert(std::fabs(leftSlot->buffer[i] - expectedL) < 1e-5f);
      assert(std::fabs(objSlot->buffer[i] - 0.50f) < 1e-6f);
    }
    assert(allocations.load() == before);
  }

  // 6. Mid-frame resetForDeviceRecovery() on a NEW_SEGMENT frame must not wipe
  //    events already applied to that frame on retry prepare() or
  //    skipFrame(..., alreadyRendered = true).
  {
    auto mix = std::make_unique<SpatialMixer>();
    Buffers buffers;
    auto prepareBuffer = makePrepare(*mix, buffers);
    auto resolve = [&](uint8_t lbl, uint32_t id) -> SpatialMixer::Slot * {
      auto *s = mix->slot(key(lbl, id), lbl == 24, lbl);
      if (s && !s->buffer)
        prepareBuffer(*s);
      return s;
    };
    uint8_t lfeR[2]{3, 1};
    uint8_t lr[2]{0, 1};
    NspEvent muteLfe{};
    muteLfe.id = NSP_BED_EVENT_ID_FLAG | 0u;
    muteLfe.sample_pos = 0;
    muteLfe.gain_db = -128.f;
    NspFrame f0{pcm.data(), lfeR, nullptr, &muteLfe, 0, 48000,
                samples,    2,    0,       1,        0};

    NspEvent seg2Atten{};
    seg2Atten.id = NSP_BED_EVENT_ID_FLAG | 0u;
    seg2Atten.sample_pos = samples;
    seg2Atten.gain_db = -6.f;
    NspFrame f1{pcm.data(),
                lr,
                nullptr,
                &seg2Atten,
                0,
                48000,
                samples,
                2,
                0,
                1,
                NSP_FRAME_FLAG_NEW_SEGMENT};

    uint64_t before = allocations.load();
    uint32_t ev = 0;
    uint64_t nonzero = 0;
    mix->beginCycle();
    assert(mix->prepare(f0, 0, noFuture, resolve, fixed) == SpatialMixer::PrepareResult::Ready);
    assert(mix->render(f0, 0, ev, 0, samples, 0, nonzero));
    mix->finishCycle();

    // Render first half of NEW_SEGMENT frame f1 (applies -6 dB at samples).
    mix->beginCycle();
    for (uint32_t i = 0; i < mix->slotCount; i++)
      if (mix->slots[i].inUse)
        prepareBuffer(mix->slots[i]);
    assert(mix->prepare(f1, samples, noFuture, resolve, fixed) == SpatialMixer::PrepareResult::Ready);
    ev = 0;
    assert(mix->render(f1, samples, ev, 0, samples / 2, 0, nonzero));
    mix->finishCycle();
    assert(ev == 1);

    // Device recovery mid-frame preserves segmentResetStart == samples.
    mix->resetForDeviceRecovery();
    assert(mix->segmentResetStart == samples);

    // Retry prepare() for second half of f1 must preserve the -6 dB pose.
    mix->beginCycle();
    assert(mix->prepare(f1, samples, noFuture, resolve, fixed) == SpatialMixer::PrepareResult::Ready);
    assert(mix->render(f1, samples, ev, samples / 2, samples / 2, 0, nonzero));
    mix->finishCycle();
    auto *leftSlot = mix->slot(key(0, UINT32_MAX), false, 0);
    assert(leftSlot);
    const float expectedL = float(0.5 * std::pow(10.0, -6.0 / 20.0));
    for (uint32_t i = 0; i < samples / 2; i++)
      assert(std::fabs(leftSlot->buffer[i] - expectedL) < 1e-5f);

    // Device recovery + skipFrame(..., alreadyRendered = true) must also
    // preserve the -6 dB pose.
    mix->resetForDeviceRecovery();
    assert(mix->skipFrame(f1, samples, ev, nullptr, true));
    auto *pose0 = mix->findPose(NSP_BED_EVENT_ID_FLAG | 0u);
    assert(pose0 != nullptr);
    assert(std::fabs(pose0->value.gain - std::pow(10.0, -6.0 / 20.0)) < 1e-6);
    assert(allocations.load() == before);
  }

  // 7. Failed NEW_SEGMENT prepare() (missing lookahead or invalid channel)
  //    rolls back cleanly without clearing prior poses or segmentResetStart.
  {
    auto mix = std::make_unique<SpatialMixer>();
    Buffers buffers;
    auto prepareBuffer = makePrepare(*mix, buffers);
    auto resolve = [&](uint8_t lbl, uint32_t id) -> SpatialMixer::Slot * {
      auto *s = mix->slot(key(lbl, id), lbl == 24, lbl);
      if (s && !s->buffer)
        prepareBuffer(*s);
      return s;
    };
    uint8_t lr[2]{0, 1};
    uint8_t badLabels[2]{0, 24}; // missing object id
    NspEvent attenL{};
    attenL.id = NSP_BED_EVENT_ID_FLAG | 0u;
    attenL.sample_pos = 0;
    attenL.gain_db = -12.f;
    NspFrame f0{pcm.data(), lr, nullptr, &attenL, 0, 48000,
                samples,    2,  0,       1,       0};
    NspFrame badNewSeg{pcm.data(),
                       badLabels,
                       nullptr,
                       nullptr,
                       0,
                       48000,
                       samples,
                       2,
                       0,
                       0,
                       NSP_FRAME_FLAG_NEW_SEGMENT};
    NspFrame goodNewSeg{pcm.data(),
                        lr,
                        nullptr,
                        nullptr,
                        0,
                        48000,
                        samples,
                        2,
                        0,
                        0,
                        NSP_FRAME_FLAG_NEW_SEGMENT};

    uint64_t before = allocations.load();
    uint32_t ev = 0;
    uint64_t nonzero = 0;
    mix->beginCycle();
    assert(mix->prepare(f0, 0, noFuture, resolve, fixed) == SpatialMixer::PrepareResult::Ready);
    assert(mix->render(f0, 0, ev, 0, samples, 0, nonzero));
    mix->finishCycle();

    mix->beginCycle();
    assert(mix->prepare(badNewSeg, samples, noFuture, resolve, fixed) ==
           SpatialMixer::PrepareResult::InvalidMediaType);
    assert(mix->segmentResetStart == UINT64_MAX);
    auto *pose0 = mix->findPose(NSP_BED_EVENT_ID_FLAG | 0u);
    assert(pose0 != nullptr);
    assert(std::fabs(pose0->value.gain - std::pow(10.0, -12.0 / 20.0)) < 1e-6);

    // Retry with valid NEW_SEGMENT frame at same start resets poses cleanly.
    for (uint32_t i = 0; i < mix->slotCount; i++)
      if (mix->slots[i].inUse)
        prepareBuffer(mix->slots[i]);
    assert(mix->prepare(goodNewSeg, samples, noFuture, resolve, fixed) == SpatialMixer::PrepareResult::Ready);
    assert(mix->segmentResetStart == samples);
    assert(mix->routes[0].pose->value.gain == 1.0);
    assert(allocations.load() == before);
  }

  // 8. Skipped NEW_SEGMENT with known LFE bed label and a mute event must bind
  //    bedLabel == LFE (3) on the new pose so a subsequent reassignment to L
  //    resets ch0 to unity (gain 1) instead of leaking gain 0.
  {
    auto mix = std::make_unique<SpatialMixer>();
    Buffers buffers;
    auto prepareBuffer = makePrepare(*mix, buffers);
    auto resolve = [&](uint8_t lbl, uint32_t id) -> SpatialMixer::Slot * {
      auto *s = mix->slot(key(lbl, id), lbl == 24, lbl);
      if (s && !s->buffer)
        prepareBuffer(*s);
      return s;
    };
    uint8_t lfeLabel = 3;
    uint8_t leftLabel = 0;
    NspEvent muteLfe{};
    muteLfe.id = NSP_BED_EVENT_ID_FLAG | 0u;
    muteLfe.sample_pos = 0;
    muteLfe.gain_db = -128.f;
    NspFrame skippedNewSeg{pcm.data(),
                           &lfeLabel,
                           nullptr,
                           &muteLfe,
                           0,
                           48000,
                           samples,
                           1,
                           0,
                           1,
                           NSP_FRAME_FLAG_NEW_SEGMENT};
    NspFrame nextLeft{pcm.data(), &leftLabel, nullptr, nullptr, 0, 48000,
                      samples,    1,          0,       0,       0};

    uint64_t before = allocations.load();
    uint32_t ev = 0;
    uint64_t nonzero = 0;
    assert(mix->skipFrame(skippedNewSeg, 0, ev, nullptr, false));
    auto *lfePose = mix->findPose(NSP_BED_EVENT_ID_FLAG | 0u);
    assert(lfePose != nullptr);
    assert(lfePose->bedLabel == lfeLabel);
    assert(lfePose->value.gain == 0.0);

    mix->beginCycle();
    assert(mix->prepare(nextLeft, samples, noFuture, resolve, fixed) == SpatialMixer::PrepareResult::Ready);
    assert(mix->routes[0].pose != nullptr);
    assert(mix->routes[0].pose->bedLabel == leftLabel);
    assert(mix->routes[0].pose->value.gain == 1.0);
    ev = 0;
    assert(mix->render(nextLeft, samples, ev, 0, samples, 0, nonzero));
    mix->finishCycle();
    auto *leftSlot = mix->slot(key(0, UINT32_MAX), false, 0);
    assert(leftSlot);
    for (uint32_t i = 0; i < samples; i++)
      assert(std::fabs(leftSlot->buffer[i] - 0.50f) < 1e-6f);
    assert(allocations.load() == before);
  }

  // 9. Mute R in a two-channel bed [L, R], reduce to one channel [L], then
  //    return to [L, R]: R must reset to unity (gain 1) whether the middle
  //    frame was prepared normally or skipped via skipFrame().
  for (bool skipMiddle : {false, true}) {
    auto mix = std::make_unique<SpatialMixer>();
    Buffers buffers;
    auto prepareBuffer = makePrepare(*mix, buffers);
    auto resolve = [&](uint8_t lbl, uint32_t id) -> SpatialMixer::Slot * {
      auto *s = mix->slot(key(lbl, id), lbl == 24, lbl);
      if (s && !s->buffer)
        prepareBuffer(*s);
      return s;
    };
    uint8_t twoBeds[2]{0, 1};
    uint8_t oneBed = 0;
    NspEvent muteR{};
    muteR.id = NSP_BED_EVENT_ID_FLAG | 1u;
    muteR.sample_pos = 0;
    muteR.gain_db = -128.f;
    NspFrame f0{pcm.data(), twoBeds, nullptr, &muteR, 0, 48000,
                samples,    2,       0,       1,      0};
    NspFrame f1{pcm.data(), &oneBed, nullptr, nullptr, 0, 48000,
                samples,    1,       0,       0,       0};
    NspFrame f2{pcm.data(), twoBeds, nullptr, nullptr, 0, 48000,
                samples,    2,       0,       0,       0};

    uint64_t before = allocations.load();
    uint32_t ev = 0;
    uint64_t nonzero = 0;
    mix->beginCycle();
    assert(mix->prepare(f0, 0, noFuture, resolve, fixed) == SpatialMixer::PrepareResult::Ready);
    assert(mix->render(f0, 0, ev, 0, samples, 0, nonzero));
    mix->finishCycle();
    auto *rightSlot = mix->slot(key(1, UINT32_MAX), false, 1);
    assert(rightSlot && rightSlot->buffer[0] == 0.f);

    mix->beginCycle();
    for (uint32_t i = 0; i < mix->slotCount; i++)
      if (mix->slots[i].inUse)
        prepareBuffer(mix->slots[i]);
    if (skipMiddle) {
      ev = 0;
      assert(mix->skipFrame(f1, samples, ev, nullptr, false));
    } else {
      assert(mix->prepare(f1, samples, noFuture, resolve, fixed) == SpatialMixer::PrepareResult::Ready);
      ev = 0;
      assert(mix->render(f1, samples, ev, 0, samples, 0, nonzero));
    }
    mix->finishCycle();
    assert(mix->findPose(NSP_BED_EVENT_ID_FLAG | 1u) == nullptr);

    mix->beginCycle();
    for (uint32_t i = 0; i < mix->slotCount; i++)
      if (mix->slots[i].inUse)
        prepareBuffer(mix->slots[i]);
    assert(mix->prepare(f2, samples * 2, noFuture, resolve, fixed) == SpatialMixer::PrepareResult::Ready);
    assert(mix->routes[1].pose != nullptr);
    assert(mix->routes[1].pose->bedLabel == 1);
    assert(mix->routes[1].pose->value.gain == 1.0);
    ev = 0;
    assert(mix->render(f2, samples * 2, ev, 0, samples, 0, nonzero));
    mix->finishCycle();
    auto *leftSlot = mix->slot(key(0, UINT32_MAX), false, 0);
    assert(leftSlot && rightSlot);
    for (uint32_t i = 0; i < samples; i++) {
      assert(std::fabs(leftSlot->buffer[i] - 0.50f) < 1e-6f);
      assert(std::fabs(rightSlot->buffer[i] - 0.50f) < 1e-6f);
    }
    assert(allocations.load() == before);
  }

  puts("{\"case\":\"segment-and-bed-pose-reset\",\"kernelHeapAllocations\":0,"
       "\"passed\":true}");
}
static void deferredOamdPrepareTest() {
  constexpr uint32_t samples = 40;
  constexpr uint32_t channels = 12;
  std::vector<int32_t> pcm(size_t(channels) * samples, 4194304); // 0.5f
  std::vector<uint8_t> unknownLabels(channels, 255);
  std::vector<uint8_t> declLabels(channels, 24);
  declLabels[0] = 0; // L
  declLabels[1] = 1; // R
  declLabels[2] = 2; // C
  declLabels[3] = 3; // LFE
  std::vector<NspObject> declObjs;
  for (uint32_t ch = 4; ch < channels; ch++)
    declObjs.push_back({100u + ch, ch});

  NspFrame unknownStartup{pcm.data(), unknownLabels.data(), nullptr, nullptr,
                          0,          48000,                samples, channels,
                          0,          0,                    0};
  NspFrame unknownNewSeg{pcm.data(),
                         unknownLabels.data(),
                         nullptr,
                         nullptr,
                         0,
                         48000,
                         samples,
                         channels,
                         0,
                         0,
                         NSP_FRAME_FLAG_NEW_SEGMENT};
  NspFrame oamdDecl{pcm.data(),
                    declLabels.data(),
                    declObjs.data(),
                    nullptr,
                    0,
                    48000,
                    samples,
                    channels,
                    uint32_t(declObjs.size()),
                    0,
                    0};

  auto noFuture = [](size_t, NspFrame &) { return false; };
  auto makeResolve = [](SpatialMixer &mix, Buffers &buffers) {
    return [&](uint8_t lbl, uint32_t id) -> SpatialMixer::Slot * {
      auto *s = mix.slot(key(lbl, id), lbl == 24, lbl);
      if (s && !s->buffer) {
        s->buffer = buffers.data.data() + size_t(s - mix.slots.data()) * 4096;
        memset(s->buffer, 0, samples * 4);
      }
      return s;
    };
  };

  Buffers buffers;

  // Case 1: Startup (frame 0) with Unknown labels and empty lookahead returns
  // NeedMoreData without mutating mixer state, then Ready once 1 declaring OAMD
  // frame is queued (rendering 480 nonzero samples = 12ch * 40 samples).
  {
    auto mix = std::make_unique<SpatialMixer>();
    auto resolve = makeResolve(*mix, buffers);
    uint64_t before = allocations.load();
    mix->beginCycle();
    assert(mix->prepare(unknownStartup, 0, noFuture, resolve, fixed) ==
           SpatialMixer::PrepareResult::NeedMoreData);
    assert(mix->channels == 0 && !mix->routesValid &&
           mix->activeSlotCount() == 0);

    // Second NEW_SEGMENT arriving before any declaration returns
    // InvalidMediaType.
    auto secondSegFuture = [&](size_t i, NspFrame &out) {
      if (i == 0) {
        out = unknownNewSeg;
        return true;
      }
      return false;
    };
    assert(mix->prepare(unknownStartup, 0, secondSegFuture, resolve, fixed) ==
           SpatialMixer::PrepareResult::InvalidMediaType);
    assert(mix->channels == 0 && !mix->routesValid);

    // Once the declaring OAMD frame is queued, prepare returns Ready and
    // render produces 480 nonzero samples.
    auto oamdFuture = [&](size_t i, NspFrame &out) {
      if (i == 0) {
        out = oamdDecl;
        return true;
      }
      return false;
    };
    assert(mix->prepare(unknownStartup, 0, oamdFuture, resolve, fixed) ==
           SpatialMixer::PrepareResult::Ready);
    uint32_t ev = 0;
    uint64_t nonzero = 0;
    assert(mix->render(unknownStartup, 0, ev, 0, samples, 0, nonzero));
    mix->finishCycle();
    assert(nonzero == uint64_t(channels) * samples);
    assert(allocations.load() == before);
  }

  // Case 2: Mid-stream substream change (frame 24) with NEW_SEGMENT + Unknown
  // labels returns NeedMoreData on empty lookahead, InvalidMediaType if a
  // second NEW_SEGMENT arrives before declaration, and Ready once the declaring
  // OAMD frame is queued.
  {
    auto mix = std::make_unique<SpatialMixer>();
    auto resolve = makeResolve(*mix, buffers);
    uint64_t before = allocations.load();
    mix->beginCycle();
    assert(mix->prepare(oamdDecl, 0, noFuture, resolve, fixed) ==
           SpatialMixer::PrepareResult::Ready);
    uint32_t ev = 0;
    uint64_t nonzero = 0;
    assert(mix->render(oamdDecl, 0, ev, 0, samples, 0, nonzero));
    mix->finishCycle();

    const uint64_t frame24Start = uint64_t(24) * samples;
    mix->beginCycle();
    for (uint32_t i = 0; i < mix->slotCount; i++)
      if (mix->slots[i].inUse) {
        mix->slots[i].buffer = buffers.data.data() + size_t(i) * 4096;
        memset(mix->slots[i].buffer, 0, samples * 4);
      }
    assert(mix->prepare(unknownNewSeg, frame24Start, noFuture, resolve,
                        fixed) == SpatialMixer::PrepareResult::NeedMoreData);

    auto secondSegFuture = [&](size_t i, NspFrame &out) {
      if (i == 0) {
        out = unknownNewSeg;
        return true;
      }
      return false;
    };
    assert(mix->prepare(unknownNewSeg, frame24Start, secondSegFuture, resolve,
                        fixed) ==
           SpatialMixer::PrepareResult::InvalidMediaType);

    auto oamdFuture = [&](size_t i, NspFrame &out) {
      if (i == 0) {
        out = oamdDecl;
        return true;
      }
      return false;
    };
    assert(mix->prepare(unknownNewSeg, frame24Start, oamdFuture, resolve,
                        fixed) == SpatialMixer::PrepareResult::Ready);
    ev = 0;
    nonzero = 0;
    assert(mix->render(unknownNewSeg, frame24Start, ev, 0, samples, 0,
                       nonzero));
    mix->finishCycle();
    assert(nonzero == uint64_t(channels) * samples);
    assert(allocations.load() == before);
  }

  // Case 3: With drcEnabled = true, the NeedMoreData path must not advance or
  // mutate DRC state while waiting for OAMD labels (both at startup and across
  // a mid-stream NEW_SEGMENT with an active DRC ramp). Once labels arrive and
  // prepare() returns Ready, render() applies the DRC state cleanly.
  {
    auto mix = std::make_unique<SpatialMixer>();
    mix->drcEnabled = true;
    auto resolve = makeResolve(*mix, buffers);
    uint64_t before = allocations.load();

    // 3a. Startup NeedMoreData leaves DRC state completely untouched.
    mix->beginCycle();
    assert(mix->prepare(unknownStartup, 0, noFuture, resolve, fixed) ==
           SpatialMixer::PrepareResult::NeedMoreData);
    assert(mix->drcAppliedStart == UINT64_MAX);
    assert(mix->drcFromGain == 1.0 && mix->drcGain == 1.0);
    assert(mix->drcAt == 0 && mix->drcRamp == 0 && mix->drcEventCursor == 0);
    mix->finishCycle();

    // Render frame 0 with an active DRC ramp (1.0 -> 0.25 over 640 samples).
    auto oamdFuture = [&](size_t i, NspFrame &out) {
      if (i == 0) {
        out = oamdDecl;
        return true;
      }
      return false;
    };
    NspDrcEvent rampEv{0u, 0.25f, 640u};
    NspFrameLoudness rampLoud{0.25f, 640u, NSP_DIALOGUE_LEVEL_NONE, 0};
    mix->beginCycle();
    assert(mix->prepare(unknownStartup, 0, oamdFuture, resolve, fixed) ==
           SpatialMixer::PrepareResult::Ready);
    uint32_t ev = 0;
    uint64_t nonzero = 0;
    assert(mix->render(unknownStartup, 0, ev, 0, samples, 0, nonzero, &rampLoud,
                       &rampEv, 1));
    mix->finishCycle();
    assert(mix->drcAppliedStart == 0);
    assert(mix->drcFromGain == 1.0 && mix->drcGain == 0.25);
    assert(mix->drcAt == 0 && mix->drcRamp == 640u && mix->drcEventCursor == 1);

    // 3b. Mid-stream NEW_SEGMENT + Unknown labels returning NeedMoreData across
    // multiple cycles must not reset or advance the in-progress DRC ramp.
    const uint64_t frame24Start = uint64_t(24) * samples;
    for (int waitCycle = 0; waitCycle < 3; waitCycle++) {
      mix->beginCycle();
      for (uint32_t i = 0; i < mix->slotCount; i++)
        if (mix->slots[i].inUse) {
          mix->slots[i].buffer = buffers.data.data() + size_t(i) * 4096;
          memset(mix->slots[i].buffer, 0, samples * 4);
        }
      assert(mix->prepare(unknownNewSeg, frame24Start, noFuture, resolve,
                          fixed) == SpatialMixer::PrepareResult::NeedMoreData);
      mix->finishCycle();
      assert(mix->drcAppliedStart == 0);
      assert(mix->drcFromGain == 1.0 && mix->drcGain == 0.25);
      assert(mix->drcAt == 0 && mix->drcRamp == 640u &&
             mix->drcEventCursor == 1);
    }

    // Once the declaring OAMD frame arrives, prepare() returns Ready and
    // render() resets DRC for NEW_SEGMENT and applies the new segment's event.
    NspDrcEvent newSegEv{frame24Start, 0.5f, 160u};
    NspFrameLoudness newSegLoud{0.5f, 160u, NSP_DIALOGUE_LEVEL_NONE, 0};
    mix->beginCycle();
    for (uint32_t i = 0; i < mix->slotCount; i++)
      if (mix->slots[i].inUse) {
        mix->slots[i].buffer = buffers.data.data() + size_t(i) * 4096;
        memset(mix->slots[i].buffer, 0, samples * 4);
      }
    assert(mix->prepare(unknownNewSeg, frame24Start, oamdFuture, resolve,
                        fixed) == SpatialMixer::PrepareResult::Ready);
    ev = 0;
    nonzero = 0;
    assert(mix->render(unknownNewSeg, frame24Start, ev, 0, samples, 0, nonzero,
                       &newSegLoud, &newSegEv, 1));
    mix->finishCycle();
    assert(mix->drcAppliedStart == frame24Start);
    assert(mix->drcFromGain == 1.0 && mix->drcGain == 0.5);
    assert(mix->drcAt == int64_t(frame24Start) && mix->drcRamp == 160u &&
           mix->drcEventCursor == 1);
    // First sample of new segment starts at reset unity (1.0) * 0.5 PCM = 0.5.
    assert(std::fabs(mix->routes[0].slot->buffer[0] - 0.5f) < 1e-6f);
    assert(allocations.load() == before);
  }

  puts("{\"case\":\"deferred-oamd-prepare\",\"kernelHeapAllocations\":0,"
       "\"passed\":true}");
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
  statefulEventDrivenDrcRampsTest();
  deviceRecoveryResetTest();
  droppedFrameStateContinuityTest();
  segmentAndBedPoseResetTest();
  deferredOamdPrepareTest();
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
