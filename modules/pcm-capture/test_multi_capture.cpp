// Exercise the real producer with queues owned by this test process.
#include "pcm_capture.cpp"
#include <cassert>

struct OwnedQueue {
    std::array<unsigned char, 0x200> object{};
    std::array<uint64_t, 4> control{};
    std::array<float, 8192> samples{};
    QueueInfo info;

    explicit OwnedQueue(uintptr_t vtable) {
        memcpy(object.data() + 0x1e0, &vtable, sizeof(vtable));
        info.base = reinterpret_cast<uintptr_t>(object.data());
        info.mapping = reinterpret_cast<uintptr_t>(samples.data());
        info.control = reinterpret_cast<uintptr_t>(control.data());
        info.pid = GetCurrentProcessId();
        info.capacity = sizeof(samples);
        info.channels = 2;
        info.mask = 3;
        info.align = 8;
    }

    void append(float value, uint32_t frames = 480) {
        for (uint32_t sample = 0; sample < frames * 2; ++sample)
            samples[(control[2] / 4 + sample) % samples.size()] = value;
        control[2] += frames * info.align;
    }
};

static void test_roster() {
    PcmSourcePool pool;
    for (uint32_t lane = 0; lane < PCM_SOURCE_LIMIT; ++lane) {
        PcmSourceKey key;
        key.base = lane + 1;
        assert(pool.vacant() == static_cast<int>(lane));
        assert(pool.bind(lane, key, 1));
    }
    assert(pool.vacant() == -1);
    pool.slots[1].lastProgress = PCM_SOURCE_IDLE_NS;
    pool.expire(PCM_SOURCE_IDLE_NS + 1);
    assert(pool.retirements == 7);
    assert(pool.slots[1].active);
    const uint64_t oldLease = pool.slots[0].lease;
    PcmSourceKey replacement;
    replacement.base = 100;
    assert(pool.bind(0, replacement, PCM_SOURCE_IDLE_NS + 1));
    assert(pool.slots[0].lease == oldLease + 1);
    pool.retire(0, oldLease);
    assert(pool.slots[0].active);
}

static void test_session_notification_com() {
    struct FakeAudioSessionEnumerator final : IAudioSessionEnumerator {
        std::atomic<LONG> refs{0};
        HRESULT getCountHr = S_OK;
        int count = 3;
        uint32_t getCountCalls = 0;

        HRESULT STDMETHODCALLTYPE QueryInterface(REFIID riid, void** ppv) override {
            if (!ppv) return E_POINTER;
            if (riid == __uuidof(IUnknown) || riid == __uuidof(IAudioSessionEnumerator)) {
                *ppv = static_cast<IAudioSessionEnumerator*>(this);
                AddRef();
                return S_OK;
            }
            *ppv = nullptr;
            return E_NOINTERFACE;
        }
        ULONG STDMETHODCALLTYPE AddRef() override { return static_cast<ULONG>(++refs); }
        ULONG STDMETHODCALLTYPE Release() override { return static_cast<ULONG>(--refs); }
        HRESULT STDMETHODCALLTYPE GetCount(int* sessionCount) override {
            ++getCountCalls;
            if (FAILED(getCountHr)) return getCountHr;
            if (sessionCount) *sessionCount = count;
            return S_OK;
        }
        HRESULT STDMETHODCALLTYPE GetSession(int, IAudioSessionControl** session) override {
            if (session) *session = nullptr;
            return E_NOTIMPL;
        }
    };

    struct FakeAudioSessionManager2 final : IAudioSessionManager2 {
        HRESULT registerHr = S_OK;
        HRESULT getEnumeratorHr = S_OK;
        FakeAudioSessionEnumerator enumerator{};
        IAudioSessionNotification* registered = nullptr;
        uint32_t registerCalls = 0;
        uint32_t unregisterCalls = 0;

        HRESULT STDMETHODCALLTYPE QueryInterface(REFIID riid, void** ppv) override {
            if (!ppv) return E_POINTER;
            if (riid == __uuidof(IUnknown) || riid == __uuidof(IAudioSessionManager) ||
                riid == __uuidof(IAudioSessionManager2)) {
                *ppv = static_cast<IAudioSessionManager2*>(this);
                return S_OK;
            }
            *ppv = nullptr;
            return E_NOINTERFACE;
        }
        ULONG STDMETHODCALLTYPE AddRef() override { return 1; }
        ULONG STDMETHODCALLTYPE Release() override { return 1; }
        HRESULT STDMETHODCALLTYPE GetAudioSessionControl(LPCGUID, DWORD, IAudioSessionControl** out) override {
            if (out) *out = nullptr;
            return E_NOTIMPL;
        }
        HRESULT STDMETHODCALLTYPE GetSimpleAudioVolume(LPCGUID, DWORD, ISimpleAudioVolume** out) override {
            if (out) *out = nullptr;
            return E_NOTIMPL;
        }
        HRESULT STDMETHODCALLTYPE GetSessionEnumerator(IAudioSessionEnumerator** out) override {
            if (FAILED(getEnumeratorHr)) {
                if (out) *out = nullptr;
                return getEnumeratorHr;
            }
            enumerator.AddRef();
            if (out) *out = &enumerator;
            return S_OK;
        }
        HRESULT STDMETHODCALLTYPE RegisterSessionNotification(IAudioSessionNotification* n) override {
            ++registerCalls;
            if (FAILED(registerHr)) return registerHr;
            registered = n;
            if (registered) registered->AddRef();
            return S_OK;
        }
        HRESULT STDMETHODCALLTYPE UnregisterSessionNotification(IAudioSessionNotification* n) override {
            ++unregisterCalls;
            if (registered == n && registered) {
                registered->Release();
                registered = nullptr;
            }
            return S_OK;
        }
        HRESULT STDMETHODCALLTYPE RegisterDuckNotification(LPCWSTR, IAudioVolumeDuckNotification*) override {
            return E_NOTIMPL;
        }
        HRESULT STDMETHODCALLTYPE UnregisterDuckNotification(IAudioVolumeDuckNotification*) override {
            return E_NOTIMPL;
        }
    };

    HANDLE wake = CreateEventW(nullptr, FALSE, FALSE, nullptr);
    assert(wake != nullptr);
    std::atomic<uint32_t> wakeFlags{PCM_WAKE_NONE};

    // 1. Success: Register -> GetSessionEnumerator -> GetCount -> Release, then OnSessionCreated wakes.
    {
        FakeAudioSessionManager2 manager;
        auto* notification = new PcmSessionNotification(wake, &wakeFlags);
        assert(enable_session_notifications(&manager, notification));
        assert(manager.registerCalls == 1 && manager.unregisterCalls == 0);
        assert(manager.enumerator.getCountCalls == 1 && manager.enumerator.refs.load() == 0);
        assert(manager.registered == notification);
        assert(SUCCEEDED(notification->OnSessionCreated(nullptr)));
        assert((wakeFlags.load() & PCM_WAKE_SESSION_CREATED) != 0);
        assert(WaitForSingleObject(wake, 0) == WAIT_OBJECT_0);
        notification->detach();
        assert(SUCCEEDED(manager.UnregisterSessionNotification(notification)));
        assert(notification->Release() == 0);
    }

    // 2. GetSessionEnumerator failure: rolls back registration and suppresses callbacks.
    {
        wakeFlags.store(PCM_WAKE_NONE);
        ResetEvent(wake);
        FakeAudioSessionManager2 manager;
        manager.getEnumeratorHr = E_FAIL;
        auto* notification = new PcmSessionNotification(wake, &wakeFlags);
        assert(!enable_session_notifications(&manager, notification));
        assert(manager.registerCalls == 1 && manager.unregisterCalls == 1);
        assert(manager.registered == nullptr);
        assert(manager.enumerator.getCountCalls == 0 && manager.enumerator.refs.load() == 0);
        assert(SUCCEEDED(notification->OnSessionCreated(nullptr)));
        assert(wakeFlags.load() == PCM_WAKE_NONE);
        assert(WaitForSingleObject(wake, 0) == WAIT_TIMEOUT);
        assert(notification->Release() == 0);
    }

    // 3. GetCount failure: releases enumerator, rolls back registration, and suppresses callbacks.
    {
        wakeFlags.store(PCM_WAKE_NONE);
        ResetEvent(wake);
        FakeAudioSessionManager2 manager;
        manager.enumerator.getCountHr = E_FAIL;
        auto* notification = new PcmSessionNotification(wake, &wakeFlags);
        assert(!enable_session_notifications(&manager, notification));
        assert(manager.registerCalls == 1 && manager.unregisterCalls == 1);
        assert(manager.registered == nullptr);
        assert(manager.enumerator.getCountCalls == 1 && manager.enumerator.refs.load() == 0);
        assert(SUCCEEDED(notification->OnSessionCreated(nullptr)));
        assert(wakeFlags.load() == PCM_WAKE_NONE);
        assert(WaitForSingleObject(wake, 0) == WAIT_TIMEOUT);
        assert(notification->Release() == 0);
    }

    CloseHandle(wake);
}

int main() {
    test_roster();
    test_session_notification_com();
    PcmCapture capture;
    capture.multi = true;
    capture.process = GetCurrentProcess();
    capture.host = GetCurrentProcessId();
    capture.image = 0x10000000;
    uintptr_t vtable_rva = 0;
    for (const auto& profile : NSP_PCM_PROFILES)
        if (profile.level == NSP_PCM_ANCHOR) { vtable_rva = profile.inputVtableRva; break; }
    assert(vtable_rva);
    capture.inputVtable = capture.image + vtable_rva;
    capture.baseName = L"Local\\NSP-Multi-Test-" + std::to_wstring(GetCurrentProcessId()) + L"-" + std::to_wstring(pcm_qpc_ns());
    capture.baseEvent = capture.baseName + L"-event";
    for (uint32_t lane = 0; lane < PCM_SOURCE_INITIAL; ++lane) assert(capture.prepare(lane));
    assert(nsp_pcm_capture_source_mask(&capture) == 15);
    assert(nsp_pcm_capture_activate_source(&capture, 4) == -1);

    std::array<OwnedQueue, 9> sources{
        OwnedQueue(capture.inputVtable), OwnedQueue(capture.inputVtable), OwnedQueue(capture.inputVtable),
        OwnedQueue(capture.inputVtable), OwnedQueue(capture.inputVtable), OwnedQueue(capture.inputVtable),
        OwnedQueue(capture.inputVtable), OwnedQueue(capture.inputVtable), OwnedQueue(capture.inputVtable)};
    std::vector<QueueInfo> candidates;
    for (uint32_t lane = 0; lane < PCM_SOURCE_INITIAL; ++lane) candidates.push_back(sources[lane].info);
    capture.select_sources(candidates);
    std::array<PcmCapture::ReaderState, PCM_SOURCE_LIMIT> cursors{};
    std::array<float, 16384> scratch{};
    auto poll = [&](uint32_t lane) {
        capture.capture_one(lane, capture.pool.slots[lane], capture.queues[lane], cursors[lane], scratch.data());
    };
    for (uint32_t lane = 0; lane < PCM_SOURCE_INITIAL; ++lane) {
        assert(nsp_pcm_capture_activate_source(&capture, lane) == 0);
        poll(lane);
        sources[lane].append(static_cast<float>(lane + 1));
        poll(lane);
        auto& block = capture.transports[lane].ring->blocks[0];
        assert(block.ready == 1 && block.descriptor.frames == 480);
        assert(block.descriptor.generation == 1);
        for (uint32_t i = 0; i < 960; ++i) assert(block.pcm[i] == static_cast<float>(lane + 1));
        InterlockedExchange(&block.ready, 0);
    }
    for (uint32_t lane = PCM_SOURCE_INITIAL; lane < PCM_SOURCE_LIMIT; ++lane)
        candidates.push_back(sources[lane].info);
    capture.select_sources(candidates);
    assert(nsp_pcm_capture_source_mask(&capture) == 255);
    // A delayed consumer starts at the latest cursor, without replaying audio
    // produced while its slot was waiting for the control-plane attachment.
    sources[4].append(5);
    poll(4);
    assert(capture.transports[4].packets == 0);
    assert(nsp_pcm_capture_activate_source(&capture, 4) == 0);
    poll(4);
    sources[4].append(6);
    poll(4);
    auto& fifth = capture.transports[4].ring->blocks[0];
    assert(fifth.ready == 1 && fifth.descriptor.firstSourceFrame == 480);
    assert(fifth.pcm[0] == 6);

    candidates.push_back(sources[8].info);
    capture.select_sources(candidates);
    assert(capture.pool.capacityMisses == 1);
    assert(capture.pool.slots[0].key.base == sources[0].info.base);
    const uint64_t oldLease = capture.pool.slots[0].lease;
    capture.retire(0, oldLease);
    candidates.erase(candidates.begin());
    capture.select_sources(candidates);
    assert(capture.pool.slots[0].key.base == sources[8].info.base);
    assert(capture.pool.slots[0].lease == oldLease + 1);
    poll(0);
    sources[8].append(9);
    poll(0);
    auto& replacement = capture.transports[0].ring->blocks[1];
    assert(replacement.ready == 1 && replacement.descriptor.generation == 2);
    assert(replacement.pcm[0] == 9);
    // An advancing silent stream remains registered.
    sources[1].append(0);
    poll(1);
    assert(capture.transports[1].ring->blocks[1].pcm[0] == 0);
    assert(capture.pool.slots[1].active);

    // A stalled consumer only loses its own new data. The other source still
    // publishes in its own ring, with no shared cursor or ring index.
    for (uint32_t i = 0; i < PCM_SLOTS; ++i) {
        sources[8].append(9);
        poll(0);
    }
    const auto dropsBefore = capture.dropped.load();
    sources[8].append(9);
    poll(0);
    assert(capture.dropped == dropsBefore + 1);
    sources[1].append(2);
    poll(1);
    assert(capture.transports[1].ring->blocks[2].ready == 1);
    assert(capture.transports[1].ring->blocks[2].pcm[0] == 2);

    // A verified queue format replacement retires the old binding immediately.
    const auto previousLease = capture.pool.slots[1].lease;
    auto changed = sources[1].info;
    changed.mask = 12;
    auto found = std::find_if(candidates.begin(), candidates.end(), [&](const auto& q) { return q.base == changed.base; });
    assert(found != candidates.end());
    *found = changed;
    capture.select_sources(candidates);
    assert(capture.pool.slots[1].lease == previousLease + 1);
    assert(capture.pool.slots[1].key.mask == 12);

    // An APPX replay can reuse its queue address, mapping and control block.
    auto& reused = sources[1];
    changed.streamId = {1, 2};
    memcpy(reused.object.data() + 0x50, &changed.mapping, sizeof(changed.mapping));
    memcpy(reused.object.data() + 0x58, &changed.control, sizeof(changed.control));
    memcpy(reused.object.data() + 0xe0, &changed.streamId, sizeof(changed.streamId));
    *found = changed;
    capture.select_sources(candidates);
    const auto firstStreamLease = capture.pool.slots[1].lease;
    poll(1);
    reused.append(3);
    poll(1);
    const auto packetsBeforeReplay = capture.transports[1].packets.load();
    changed.streamId = {3, 4};
    memcpy(reused.object.data() + 0xe0, &changed.streamId, sizeof(changed.streamId));
    reused.append(4);
    poll(1);
    assert(capture.transports[1].packets == packetsBeforeReplay);
    assert(!capture.pool.slots[1].active);
    *found = changed;
    capture.select_sources(candidates);
    assert(capture.pool.slots[1].lease == firstStreamLease + 1);
    poll(1);
    reused.append(5);
    poll(1);
    assert(capture.transports[1].packets == packetsBeforeReplay + 1);

    // The verified 8-channel APPX producer can commit more than 64 KiB at once.
    std::vector<float> largeRing(0x4b000 / sizeof(float), 6);
    changed.mapping = reinterpret_cast<uintptr_t>(largeRing.data());
    changed.capacity = 0x4b000;
    changed.align = 32;
    changed.channels = 8;
    changed.mask = 0x63f;
    changed.streamId = {5, 6};
    memcpy(reused.object.data() + 0x50, &changed.mapping, sizeof(changed.mapping));
    memcpy(reused.object.data() + 0xe0, &changed.streamId, sizeof(changed.streamId));
    reused.control[2] = 0;
    *found = changed;
    capture.select_sources(candidates);
    poll(1);
    const auto framesBeforeBurst = capture.transports[1].frames.load();
    const auto firstBlock = cursors[1].index;
    reused.control[2] = 168960;
    for (unsigned i = 0; i < 3; ++i) poll(1);
    assert(capture.transports[1].frames == framesBeforeBurst + 5280);
    auto& blocks = capture.transports[1].ring->blocks;
    assert(blocks[firstBlock % PCM_SLOTS].descriptor.frames == 2048);
    assert(blocks[(firstBlock + 2) % PCM_SLOTS].descriptor.frames == 1184);
    assert(blocks[(firstBlock + 2) % PCM_SLOTS].pcm[0] == 6);

    char stats[8192]{};
    capture.stats(stats, sizeof(stats));
    assert(strstr(stats, "\"capacityMisses\":1"));
    assert(strstr(stats, "\"slot\":7"));

    // Verify reader retirement signals discovery wake event and wakeFlags.
    capture.wakeFlags.store(PCM_WAKE_NONE);
    ResetEvent(capture.wake);
    const auto wakeLease = capture.pool.slots[0].lease;
    capture.retire(0, wakeLease);
    assert((capture.wakeFlags.load() & PCM_WAKE_SLOT_RETIRED) != 0);
    assert(WaitForSingleObject(capture.wake, 0) == WAIT_OBJECT_0);

    // Verify lightweight sync_and_expire expires idle slots after PCM_SOURCE_IDLE_NS.
    const uint64_t expireBase = pcm_qpc_ns();
    {
        std::lock_guard guard(capture.lock);
        for (uint32_t i = 0; i < PCM_SOURCE_LIMIT; ++i) {
            if (capture.pool.slots[i].active) {
                capture.pool.slots[i].lastProgress = expireBase;
                capture.transports[i].lastProgress.store(expireBase);
            }
        }
    }
    const auto stillHealthy = capture.sync_and_expire(expireBase + PCM_SOURCE_IDLE_NS - 1);
    assert(stillHealthy.activeSlots > 0 && stillHealthy.expiredCount == 0);
    const auto expiredAll = capture.sync_and_expire(expireBase + PCM_SOURCE_IDLE_NS);
    assert(expiredAll.activeSlots == 0 && expiredAll.expiredCount == stillHealthy.activeSlots);

    puts("PCM multi capture: four prepared, eight candidates, ninth rejected, reuse and independent samples passed");
}
