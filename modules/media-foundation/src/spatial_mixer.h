// SPDX-License-Identifier: Apache-2.0
#pragma once
#include "../include/nsp_decoder.h"
#include <algorithm>
#include <array>
#include <cmath>
#include <cstdint>
#include <limits>

// Device-independent PCM/metadata kernel. No heap allocation or atomic RMW in
// its sample loop. The caller owns the frame and the current output buffers.
struct SpatialMixer {
  static constexpr uint32_t maxSignals = 160, maxPoses = 512;
  struct Pose {
    std::array<double, 3> position{}, from{}, size{};
    double gain = 1, fromGain = 1;
    int64_t at = 0;
    uint32_t ramp = 0;
  };
  struct PoseEntry {
    uint32_t id = 0;
    Pose value{};
    int slot = -1;
    uint8_t bedLabel = 255;
    bool inUse = false;
    uint64_t lastActiveCycle = 0;
  };
  struct Slot {
    uint64_t key = 0;
    uint32_t type = 0;
    bool dynamic = false;
    bool inUse = false;
    bool usedThisCycle = false;
    void *native = nullptr;
    float *buffer = nullptr;
    float *savedBuffer = nullptr;
    uint32_t bytes = 0;
    float lastSample = 0.f, slipSample = 0.f;
    std::array<float, 3> position{};
    PoseEntry *pendingPose = nullptr;
    int64_t lastPositionSample = 0;
    bool positionPending = false, positioned = false;
  };
  struct Route {
    Slot *slot = nullptr;
    PoseEntry *pose = nullptr;
    std::array<float, 3> fixed{};
    bool dynamicPosition = false;
    float scale = 1.f;
  };
  struct NoopSlotCleanup {
    void operator()(Slot &) const {}
  };
  std::array<Slot, maxSignals> slots{};
  std::array<PoseEntry, maxPoses> poses{};
  std::array<Route, maxSignals> routes{};
  std::array<uint8_t, maxSignals> knownLabels{};
  std::array<uint32_t, maxSignals> knownIds{};
  uint32_t slotCount = 0, poseCount = 0, channels = 0;
  uint64_t mappedStart = UINT64_MAX, segmentResetStart = UINT64_MAX,
           cycleIndex = 0;
  uint64_t mappingChecks = 0, routeBuilds = 0, positionCalculations = 0;
  bool routesValid = false;
  bool pendingSegmentBoundary = false;
  bool drcEnabled = false;
  double drcFromGain = 1., drcGain = 1.;
  int64_t drcAt = 0;
  uint32_t drcRamp = 0;
  uint64_t drcAppliedStart = UINT64_MAX;
  uint32_t drcEventCursor = 0;
  static constexpr bool isKnownBedLabel(uint8_t label) {
    return label <= 29 && label != 24;
  }
  static std::array<double, 3> fixedPosition(uint8_t label) {
    switch (label) {
    case 0:
      return {-1, 1, 0};
    case 1:
      return {1, 1, 0};
    case 2:
      return {0, 1, 0};
    case 4:
      return {-1, 0, 0};
    case 5:
      return {1, 0, 0};
    case 6:
      return {-1, 1, 1};
    case 7:
      return {1, 1, 1};
    case 8:
      return {-1, 0, 1};
    case 9:
      return {1, 0, 1};
    case 10:
      return {-1, -1, 1};
    case 11:
      return {1, -1, 1};
    case 12:
      return {-.5, 1, 0};
    case 13:
      return {.5, 1, 0};
    case 14:
      return {-1, -1, 0};
    case 15:
      return {1, -1, 0};
    case 16:
      return {0, -1, 0};
    case 17:
      return {0, 0, 1};
    case 18:
      return {-1, -.5, 0};
    case 19:
      return {1, -.5, 0};
    case 20:
      return {-1, .5, 0};
    case 21:
      return {1, .5, 0};
    case 22:
      return {0, 1, 1};
    case 25:
      return {-1, 1, .5};
    case 26:
      return {1, 1, .5};
    case 27:
      return {0, 1, .5};
    case 28:
      return {-1, -.5, .5};
    case 29:
      return {1, -.5, .5};
    default:
      return {0, 0, 0};
    }
  }
  uint32_t activeSlotCount() const {
    uint32_t count = 0;
    for (uint32_t i = 0; i < slotCount; i++)
      count += slots[i].inUse;
    return count;
  }
  uint32_t activePoseCount() const {
    uint32_t count = 0;
    for (uint32_t i = 0; i < poseCount; i++)
      count += poses[i].inUse;
    return count;
  }
  static double blend(int64_t sample, int64_t at, uint32_t duration) {
    return duration ? std::clamp(double(sample - at) / duration, 0., 1.) : 1.;
  }
  static std::array<double, 3> positionAt(const Pose &p, int64_t sample) {
    double t = blend(sample, p.at, p.ramp);
    return {p.from[0] + (p.position[0] - p.from[0]) * t,
            p.from[1] + (p.position[1] - p.from[1]) * t,
            p.from[2] + (p.position[2] - p.from[2]) * t};
  }
  static double gainAt(const Pose &p, int64_t sample) {
    double t = blend(sample, p.at, p.ramp);
    return p.fromGain + (p.gain - p.fromGain) * t;
  }
  double drcGainAt(int64_t sample) const {
    if (!drcEnabled)
      return 1.;
    double t = blend(sample, drcAt, drcRamp);
    return drcFromGain + (drcGain - drcFromGain) * t;
  }
  static std::array<float, 3> windowsPosition(const std::array<double, 3> &p) {
    return {float(p[0]), float(p[2]), float(-p[1])};
  }
  PoseEntry *findPose(uint32_t id) {
    for (uint32_t i = 0; i < poseCount; i++)
      if (poses[i].inUse && poses[i].id == id)
        return &poses[i];
    return nullptr;
  }
  int pickPoseIndex() const {
    for (uint32_t i = 0; i < poseCount; i++)
      if (!poses[i].inUse)
        return int(i);
    if (poseCount < maxPoses)
      return int(poseCount);
    int victim = -1;
    for (uint32_t i = 0; i < poseCount; i++) {
      if (!poses[i].inUse || poses[i].slot >= 0 ||
          poses[i].lastActiveCycle >= cycleIndex ||
          isPoseReferenced(&poses[i]))
        continue;
      if (victim < 0 ||
          poses[i].lastActiveCycle < poses[victim].lastActiveCycle)
        victim = int(i);
    }
    return victim;
  }
  PoseEntry *pose(uint32_t id) {
    if (auto *existing = findPose(id)) {
      existing->lastActiveCycle = cycleIndex;
      return existing;
    }
    int idx = pickPoseIndex();
    if (idx < 0)
      return nullptr;
    if (uint32_t(idx) == poseCount)
      poseCount++;
    auto &entry = poses[idx];
    entry = PoseEntry{};
    entry.id = id;
    entry.inUse = true;
    entry.lastActiveCycle = cycleIndex;
    return &entry;
  }
  Slot *slot(uint64_t key, bool dynamic, uint32_t type) {
    int freeIndex = -1;
    for (uint32_t i = 0; i < slotCount; i++) {
      if (slots[i].inUse) {
        if (slots[i].key == key)
          return &slots[i];
      } else if (freeIndex < 0) {
        freeIndex = int(i);
      }
    }
    Slot *s = nullptr;
    if (freeIndex >= 0) {
      s = &slots[freeIndex];
    } else {
      if (slotCount == maxSignals)
        return nullptr;
      s = &slots[slotCount++];
    }
    *s = Slot{};
    s->key = key;
    s->dynamic = dynamic;
    s->type = type;
    s->inUse = true;
    return s;
  }
  bool isSlotReferenced(const Slot *s) const {
    for (uint32_t ch = 0; ch < channels; ch++)
      if (routes[ch].slot == s)
        return true;
    return false;
  }
  bool isPoseReferenced(const PoseEntry *p) const {
    if (routesValid) {
      for (uint32_t ch = 0; ch < channels; ch++)
        if (routes[ch].pose == p)
          return true;
      return false;
    }
    for (uint32_t ch = 0; ch < channels; ch++) {
      uint32_t poseId =
          knownLabels[ch] == 24 ? knownIds[ch] : (NSP_BED_EVENT_ID_FLAG | ch);
      if (p->id == poseId)
        return true;
    }
    return false;
  }
  template <class Cleanup>
  uint32_t retireInactive(Cleanup cleanup) {
    uint32_t retired = 0;
    for (uint32_t i = 0; i < slotCount; i++) {
      auto &s = slots[i];
      if (!s.inUse || !s.dynamic || s.usedThisCycle || isSlotReferenced(&s))
        continue;
      cleanup(s);
      for (uint32_t p = 0; p < poseCount; p++)
        if (poses[p].inUse && poses[p].slot == int(i))
          poses[p].slot = -1;
      s = Slot{};
      retired++;
    }
    return retired;
  }
  uint32_t retireInactive() {
    return retireInactive(NoopSlotCleanup{});
  }
  void finishPosition(Slot &s) {
    if (!s.positionPending)
      return;
    s.position =
        windowsPosition(positionAt(s.pendingPose->value, s.lastPositionSample));
    s.positionPending = false;
    positionCalculations++;
  }
  void beginCycle() {
    cycleIndex++;
    for (uint32_t i = 0; i < slotCount; i++) {
      auto &s = slots[i];
      if (!s.inUse)
        continue;
      s.buffer = nullptr;
      s.savedBuffer = nullptr;
      s.bytes = 0;
      s.positioned = false;
      s.positionPending = false;
      s.usedThisCycle = false;
    }
  }
  void finishCycle() {
    for (uint32_t i = 0; i < slotCount; i++)
      if (slots[i].inUse)
        finishPosition(slots[i]);
  }
  void resetPoses() {
    for (uint32_t i = 0; i < slotCount; i++) {
      if (!slots[i].inUse)
        continue;
      if (slots[i].positionPending)
        finishPosition(slots[i]);
      slots[i].pendingPose = nullptr;
      slots[i].positionPending = false;
    }
    poses.fill(PoseEntry{});
    poseCount = 0;
    for (uint32_t ch = 0; ch < maxSignals; ch++)
      routes[ch].pose = nullptr;
  }
  void clearBedPose(uint32_t ch) {
    if (auto *p = findPose(NSP_BED_EVENT_ID_FLAG | ch)) {
      for (uint32_t i = 0; i < slotCount; i++)
        if (slots[i].inUse && slots[i].pendingPose == p) {
          if (slots[i].positionPending)
            finishPosition(slots[i]);
          slots[i].pendingPose = nullptr;
          slots[i].positionPending = false;
        }
      *p = PoseEntry{};
    }
  }
  void bindBedLabels(const std::array<uint8_t, maxSignals> &labels,
                     uint32_t count) {
    for (uint32_t ch = 0; ch < count; ch++) {
      if (labels[ch] == 24)
        continue;
      if (auto *p = findPose(NSP_BED_EVENT_ID_FLAG | ch))
        p->bedLabel = labels[ch];
    }
  }
  void resetForDeviceRecovery() {
    slots.fill(Slot{});
    slotCount = 0;
    routes.fill(Route{});
    mappedStart = UINT64_MAX;
    routesValid = false;
    for (uint32_t p = 0; p < poseCount; p++)
      if (poses[p].inUse)
        poses[p].slot = -1;
  }
  bool apply(const NspFrame &f, uint32_t &event, uint64_t sample) {
    while (event < f.event_count && f.events[event].sample_pos <= sample) {
      const auto &e = f.events[event++];
      auto *entry = pose(e.id);
      if (!entry)
        return false;
      if (entry->slot >= 0) {
        auto &s = slots[entry->slot];
        if (s.inUse && s.positionPending && s.pendingPose == entry)
          finishPosition(s);
      }
      auto &p = entry->value;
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
    return true;
  }
  void resetDrcState(uint64_t at) {
    drcFromGain = 1.;
    drcGain = 1.;
    drcAt = int64_t(at);
    drcRamp = 0;
  }
  void startDrcRamp(int64_t at, float gain, uint32_t ramp) {
    double current = drcGainAt(at);
    double target = (gain > 0.f && std::isfinite(gain)) ? double(gain) : 1.;
    drcFromGain = current;
    drcGain = target;
    drcAt = at;
    drcRamp = ramp;
  }
  void applyDrc(uint64_t start, const NspFrameLoudness *loudness,
                bool newSegment = false) {
    if (!drcEnabled || drcAppliedStart == start)
      return;
    drcAppliedStart = start;
    drcEventCursor = 0;
    if (newSegment)
      resetDrcState(start);
    if (loudness && (loudness->reserved & NSP_LOUDNESS_FLAG_DRC_HOLD) != 0)
      return;
    double target = (loudness && loudness->drc_gain > 0.f &&
                     std::isfinite(loudness->drc_gain))
                        ? double(loudness->drc_gain)
                        : 1.;
    if (target == drcGain)
      return;
    double current = drcGainAt(int64_t(start));
    drcFromGain = current;
    drcGain = target;
    drcAt = int64_t(start);
    drcRamp = loudness ? loudness->drc_ramp_duration : 0u;
  }
  void beginDrcFrame(const NspFrame &f, uint64_t start,
                     const NspFrameLoudness *loudness,
                     const NspDrcEvent *drcEvents, uint32_t drcEventCount) {
    if (!drcEnabled || drcAppliedStart == start)
      return;
    bool newSegment = (f.reserved & NSP_FRAME_FLAG_NEW_SEGMENT) != 0;
    if (drcEvents && drcEventCount > 0) {
      drcAppliedStart = start;
      drcEventCursor = 0;
      if (newSegment)
        resetDrcState(start);
      return;
    }
    applyDrc(start, loudness, newSegment);
  }
  void applyDrcEvents(const NspDrcEvent *drcEvents, uint32_t drcEventCount,
                      uint64_t sample) {
    if (!drcEnabled || !drcEvents)
      return;
    while (drcEventCursor < drcEventCount &&
           drcEvents[drcEventCursor].sample_pos <= sample) {
      const auto &e = drcEvents[drcEventCursor++];
      startDrcRamp(int64_t(e.sample_pos), e.gain, e.ramp);
    }
  }
  static bool hasCompleteLabels(const NspFrame &v) {
    if (!v.labels)
      return false;
    for (uint32_t ch = 0; ch < v.channels; ch++)
      if (v.labels[ch] == 255)
        return false;
    return true;
  }
  bool skipFrame(const NspFrame &f, uint64_t start, uint32_t &event,
                 const NspFrameLoudness *loudness = nullptr,
                 bool alreadyRendered = false,
                 const NspDrcEvent *drcEvents = nullptr,
                 uint32_t drcEventCount = 0) {
    if (!f.channels || f.channels > maxSignals)
      return false;
    bool unrendered = !alreadyRendered && mappedStart != start;
    bool newSegment = (f.reserved & NSP_FRAME_FLAG_NEW_SEGMENT) != 0;
    bool resetSegmentPoses =
        unrendered && newSegment && segmentResetStart != start;
    bool nextPendingSegmentBoundary = pendingSegmentBoundary;
    if (unrendered && newSegment)
      nextPendingSegmentBoundary = true;
    bool completeLabels = hasCompleteLabels(f);
    bool updateLayout = false;
    std::array<uint8_t, maxSignals> nextLabels{};
    std::array<uint32_t, maxSignals> nextIds{};
    if (completeLabels) {
      if (f.object_count && !f.objects)
        return false;
      nextIds.fill(UINT32_MAX);
      for (uint32_t o = 0; o < f.object_count; o++) {
        const auto &object = f.objects[o];
        if (object.channel >= f.channels)
          return false;
        nextIds[object.channel] = object.id;
      }
      bool layoutChanged = channels != f.channels;
      for (uint32_t ch = 0; ch < f.channels; ch++) {
        uint8_t label = f.labels[ch];
        uint32_t id = nextIds[ch];
        if (label == 24 ? id == UINT32_MAX : !isKnownBedLabel(label))
          return false;
        nextLabels[ch] = label;
        layoutChanged |= knownLabels[ch] != label || knownIds[ch] != id;
      }
      updateLayout = layoutChanged;
      nextPendingSegmentBoundary = false;
    }
    if (resetSegmentPoses) {
      resetPoses();
      segmentResetStart = start;
      routesValid = false;
      mappedStart = UINT64_MAX;
    } else if (updateLayout) {
      uint32_t maxCh = std::max(channels, f.channels);
      for (uint32_t ch = 0; ch < maxCh; ch++) {
        bool unchangedBed = ch < channels && ch < f.channels &&
                            knownLabels[ch] != 24 &&
                            knownLabels[ch] == nextLabels[ch];
        if (!unchangedBed) {
          if (auto *p = findPose(NSP_BED_EVENT_ID_FLAG | ch)) {
            if (pendingSegmentBoundary && ch < f.channels &&
                nextLabels[ch] != 24 && p->bedLabel == 255) {
              p->bedLabel = nextLabels[ch];
            } else {
              clearBedPose(ch);
            }
          }
        }
      }
    }
    if (updateLayout) {
      uint32_t prevChannels = channels;
      channels = f.channels;
      for (uint32_t ch = 0; ch < channels; ch++) {
        knownLabels[ch] = nextLabels[ch];
        knownIds[ch] = nextIds[ch];
      }
      for (uint32_t ch = channels; ch < prevChannels; ch++) {
        knownLabels[ch] = 0;
        knownIds[ch] = UINT32_MAX;
      }
      routes.fill(Route{});
      mappedStart = UINT64_MAX;
      routesValid = false;
    }
    if (!apply(f, event, start + f.samples))
      return false;
    if (completeLabels)
      bindBedLabels(nextLabels, f.channels);
    else if (!nextPendingSegmentBoundary && channels == f.channels)
      bindBedLabels(knownLabels, channels);
    beginDrcFrame(f, start, loudness, drcEvents, drcEventCount);
    applyDrcEvents(drcEvents, drcEventCount, start + f.samples);
    pendingSegmentBoundary = nextPendingSegmentBoundary;
    return true;
  }
  enum class PrepareResult : uint8_t {
    Ready,
    NeedMoreData,
    InvalidMediaType,
  };
  // future(i, view) only borrows queued frames while the caller remains their
  // sole consumer. resolve(label,id) returns a prepared current-cycle slot.
  template <class Future, class Resolve, class Fixed,
            class Cleanup = NoopSlotCleanup>
  PrepareResult prepare(const NspFrame &f, uint64_t start, Future future,
                        Resolve resolve, Fixed fixed, Cleanup cleanup = {}) {
    if (routesValid && mappedStart == start)
      return PrepareResult::Ready;
    mappingChecks++;
    if (!f.channels || f.channels > maxSignals)
      return PrepareResult::InvalidMediaType;
    const NspFrame *declaration = &f;
    NspFrame lookahead{};
    bool newSegment = (f.reserved & NSP_FRAME_FLAG_NEW_SEGMENT) != 0;
    bool resetSegmentPoses = newSegment && segmentResetStart != start;
    bool known = hasCompleteLabels(f);
    if (!known &&
        (newSegment || pendingSegmentBoundary || channels != f.channels)) {
      bool found = false;
      bool hitSegmentBoundary = false;
      for (size_t i = 0; future(i, lookahead); i++) {
        if (lookahead.reserved & NSP_FRAME_FLAG_NEW_SEGMENT) {
          hitSegmentBoundary = true;
          break;
        }
        if (lookahead.channels == f.channels && hasCompleteLabels(lookahead)) {
          found = true;
          break;
        }
      }
      if (!found)
        return hitSegmentBoundary ? PrepareResult::InvalidMediaType
                                  : PrepareResult::NeedMoreData;
      declaration = &lookahead;
      known = true;
    }
    uint32_t nextChannels = f.channels;
    std::array<uint8_t, maxSignals> nextLabels{};
    std::array<uint32_t, maxSignals> nextIds{};
    nextIds.fill(UINT32_MAX);
    bool changed = !routesValid || channels != nextChannels || resetSegmentPoses;
    if (known) {
      if (declaration->object_count && !declaration->objects)
        return PrepareResult::InvalidMediaType;
      for (uint32_t o = 0; o < declaration->object_count; o++) {
        const auto &object = declaration->objects[o];
        if (object.channel >= nextChannels)
          return PrepareResult::InvalidMediaType;
        nextIds[object.channel] = object.id;
      }
      for (uint32_t ch = 0; ch < nextChannels; ch++) {
        nextLabels[ch] = declaration->labels[ch];
        changed |= knownLabels[ch] != nextLabels[ch] ||
                   knownIds[ch] != nextIds[ch];
      }
    } else if (!routesValid) {
      for (uint32_t ch = 0; ch < nextChannels; ch++) {
        nextLabels[ch] = knownLabels[ch];
        nextIds[ch] = knownIds[ch];
      }
    }
    if (changed) {
      std::array<Route, maxSignals> nextRoutes{};
      std::array<bool, maxSignals> prevSlotInUse{};
      uint32_t prevSlotCount = slotCount;
      for (uint32_t i = 0; i < prevSlotCount; i++)
        prevSlotInUse[i] = slots[i].inUse;
      struct SavedPose {
        uint32_t index = 0;
        PoseEntry previous{};
      };
      std::array<SavedPose, maxSignals> savedPoses{};
      uint32_t savedPoseCount = 0;
      uint32_t prevPoseCount = poseCount;
      auto rollback = [&] {
        for (uint32_t i = savedPoseCount; i > 0; i--)
          poses[savedPoses[i - 1].index] = savedPoses[i - 1].previous;
        poseCount = prevPoseCount;
        for (uint32_t i = 0; i < slotCount; i++) {
          bool wasInUse = i < prevSlotCount && prevSlotInUse[i];
          if (!wasInUse && slots[i].inUse) {
            cleanup(slots[i]);
            slots[i] = Slot{};
          }
        }
        slotCount = prevSlotCount;
      };
      // Pass 1: validate channels, resolve slots, and reserve all existing
      // poses needed by the incoming layout before allocating any missing ones.
      for (uint32_t ch = 0; ch < nextChannels; ch++) {
        uint8_t label = nextLabels[ch];
        uint32_t id = nextIds[ch];
        if (label == 24 && id == UINT32_MAX) {
          rollback();
          return PrepareResult::InvalidMediaType;
        }
        auto *s = resolve(label, id);
        if (!s) {
          rollback();
          return PrepareResult::InvalidMediaType;
        }
        bool isObject = label == 24;
        uint32_t poseId = isObject ? id : (NSP_BED_EVENT_ID_FLAG | ch);
        PoseEntry *p = nullptr;
        if (!resetSegmentPoses) {
          p = findPose(poseId);
          if (p && !isObject && p->bedLabel != 255 && p->bedLabel != label)
            p = nullptr;
          if (p && p->lastActiveCycle < cycleIndex) {
            uint32_t idx = uint32_t(p - poses.data());
            savedPoses[savedPoseCount++] = {idx, *p};
            p->lastActiveCycle = cycleIndex;
          }
        }
        nextRoutes[ch] = {s, p, windowsPosition(fixed(label)), isObject, 1.f};
      }
      if (resetSegmentPoses) {
        resetPoses();
        segmentResetStart = start;
      }
      // Pass 2: allocate missing poses now that all existing incoming poses
      // have lastActiveCycle == cycleIndex and cannot be evicted.
      for (uint32_t ch = 0; ch < nextChannels; ch++) {
        if (nextRoutes[ch].pose)
          continue;
        bool isObject = nextRoutes[ch].dynamicPosition;
        uint32_t poseId = isObject ? nextIds[ch] : (NSP_BED_EVENT_ID_FLAG | ch);
        PoseEntry *p = findPose(poseId);
        if (!p) {
          int idx = pickPoseIndex();
          if (idx < 0) {
            rollback();
            return PrepareResult::InvalidMediaType;
          }
          savedPoses[savedPoseCount++] = {uint32_t(idx), poses[idx]};
          if (uint32_t(idx) == poseCount)
            poseCount++;
          poses[idx] = PoseEntry{};
          poses[idx].id = poseId;
          poses[idx].bedLabel = isObject ? uint8_t(255) : nextLabels[ch];
          poses[idx].inUse = true;
          poses[idx].lastActiveCycle = cycleIndex;
          p = &poses[idx];
        } else if (!isObject) {
          uint32_t idx = uint32_t(p - poses.data());
          savedPoses[savedPoseCount++] = {idx, *p};
          *p = PoseEntry{};
          p->id = poseId;
          p->bedLabel = nextLabels[ch];
          p->inUse = true;
          p->lastActiveCycle = cycleIndex;
        }
        nextRoutes[ch].pose = p;
      }
      Slot *lfeSlot = nullptr;
      bool hasLfe = false, hasLfe2 = false;
      for (uint32_t ch = 0; ch < nextChannels; ch++) {
        if (nextLabels[ch] == 3 && !nextRoutes[ch].slot->dynamic) {
          hasLfe = true;
          lfeSlot = nextRoutes[ch].slot;
        }
      }
      if (hasLfe) {
        for (uint32_t ch = 0; ch < nextChannels; ch++) {
          if (nextLabels[ch] == 23 && nextRoutes[ch].slot == lfeSlot)
            hasLfe2 = true;
        }
      }
      if (hasLfe && hasLfe2) {
        for (uint32_t ch = 0; ch < nextChannels; ch++) {
          if ((nextLabels[ch] == 3 || nextLabels[ch] == 23) &&
              nextRoutes[ch].slot == lfeSlot)
            nextRoutes[ch].scale = 0.5f;
        }
      }
      uint32_t prevChannels = channels;
      channels = nextChannels;
      for (uint32_t ch = 0; ch < channels; ch++) {
        knownLabels[ch] = nextLabels[ch];
        knownIds[ch] = nextIds[ch];
        routes[ch] = nextRoutes[ch];
        if (routes[ch].pose) {
          if (routes[ch].dynamicPosition)
            routes[ch].pose->slot = int(routes[ch].slot - slots.data());
          else
            routes[ch].pose->bedLabel = knownLabels[ch];
          routes[ch].pose->lastActiveCycle = cycleIndex;
        }
      }
      for (uint32_t ch = channels; ch < prevChannels; ch++) {
        routes[ch] = Route{};
        knownLabels[ch] = 0;
        knownIds[ch] = UINT32_MAX;
      }
      if (!resetSegmentPoses) {
        uint32_t maxCh = std::max(prevChannels, channels);
        for (uint32_t ch = 0; ch < maxCh; ch++) {
          if (ch >= channels || knownLabels[ch] == 24)
            clearBedPose(ch);
        }
      }
      routesValid = true;
      routeBuilds++;
    }
    mappedStart = start;
    pendingSegmentBoundary = false;
    return PrepareResult::Ready;
  }
  bool render(const NspFrame &f, uint64_t start, uint32_t &event,
              uint32_t sourceOffset, uint32_t count, uint32_t destination,
              uint64_t &nonzero, const NspFrameLoudness *loudness = nullptr,
              const NspDrcEvent *drcEvents = nullptr,
              uint32_t drcEventCount = 0) {
    beginDrcFrame(f, start, loudness, drcEvents, drcEventCount);
    uint32_t done = 0;
    while (done < count) {
      uint64_t at = start + sourceOffset + done;
      if (!apply(f, event, at))
        return false;
      applyDrcEvents(drcEvents, drcEventCount, at);
      uint32_t span = count - done;
      if (event < f.event_count && f.events[event].sample_pos > at)
        span =
            uint32_t(std::min<uint64_t>(span, f.events[event].sample_pos - at));
      if (drcEnabled && drcEvents && drcEventCursor < drcEventCount &&
          drcEvents[drcEventCursor].sample_pos > at)
        span = uint32_t(
            std::min<uint64_t>(span, drcEvents[drcEventCursor].sample_pos - at));
      for (uint32_t ch = 0; ch < f.channels; ch++) {
        auto &r = routes[ch];
        auto &s = *r.slot;
        if (!s.buffer)
          return false;
        s.usedThisCycle = true;
        if (r.pose)
          r.pose->lastActiveCycle = cycleIndex;
        const int32_t *src =
            f.pcm + size_t(sourceOffset + done) * f.channels + ch;
        float *dst = s.buffer + destination + done;
        for (uint32_t i = 0; i < span; i++) {
          float value = src[size_t(i) * f.channels] / 8388608.f;
          if (r.pose)
            value *= gainAt(r.pose->value, at + i);
          if (drcEnabled)
            value *= drcGainAt(at + i);
          if (r.scale != 1.f)
            value *= r.scale;
          dst[i] += value;
          nonzero += value != 0;
        }
        if (s.dynamic) {
          if (r.dynamicPosition) {
            if (s.positionPending && s.pendingPose != r.pose)
              finishPosition(s);
            s.positioned = true;
            s.positionPending = true;
            s.pendingPose = r.pose;
            s.lastPositionSample = at + span - 1;
          } else {
            if (s.positionPending)
              finishPosition(s);
            s.positioned = true;
            s.position = r.fixed;
            s.positionPending = false;
          }
        }
      }
      done += span;
    }
    return true;
  }
};
