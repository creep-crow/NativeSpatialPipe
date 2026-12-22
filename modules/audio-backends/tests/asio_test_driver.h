// SPDX-License-Identifier: Apache-2.0
#pragma once
#include "audio_platform.h"
#include "iasiodrv.h"
#include <array>
#include <atomic>
#include <chrono>
#include <cstdint>
#include <exception>
#include <iomanip>
#include <sstream>
#include <string>
#include <thread>
#include <vector>
#include <cmath>
#include <cstring>
#include <iostream>
#include <stdexcept>
#include <fstream>

namespace {
void Expect(bool value, const char* text) { if (!value) throw std::runtime_error(text); }
void LogStage(const char* prefix, const std::string& message) {
    static const auto kStartTime = std::chrono::steady_clock::now();
    const double elapsed = std::chrono::duration<double>(std::chrono::steady_clock::now() - kStartTime).count();
    std::ostringstream out;
    out << '[' << prefix << ' ' << std::fixed << std::setprecision(2) << elapsed << "s] " << message << '\n';
    std::cout << out.str() << std::flush;
}
struct ThreadStopGuard {
    std::atomic<bool>& stopFlag;
    std::thread& worker;
    ~ThreadStopGuard() noexcept {
        stopFlag.store(true, std::memory_order_release);
        if (worker.joinable()) worker.join();
    }
};
template <class Pred>
bool WaitUntil(Pred&& predicate, std::chrono::milliseconds timeout) {
    const auto deadline = std::chrono::steady_clock::now() + timeout;
    while (!predicate()) {
        if (std::chrono::steady_clock::now() >= deadline) return false;
        std::this_thread::yield();
    }
    return true;
}
void RethrowIfWorkerExited(const std::atomic<bool>& exited, const std::exception_ptr& ex) {
    if (exited.load(std::memory_order_acquire) && ex) std::rethrow_exception(ex);
}
long preferred=128, failCreate=0, failStop=0, driverSampleType=ASIOSTFloat32LSB;
double driverRate=48000;
bool allow48k=true;
std::uint64_t testClockNs=0;
bool slowStart=false, earlyResetOnCreate=false;
double earlyResetRate=96000;
int opens=0, releases=0, disposes=0, stops=0;
class FakeDriver : public IASIO {
public:
    ASIOCallbacks callbacks{};
    std::vector<ASIOBufferInfo> buffers;
    std::vector<std::vector<float>> memory;
    bool running=false;
    ULONG refs=1;
    HRESULT STDMETHODCALLTYPE QueryInterface(REFIID,void**) override { return E_NOINTERFACE; }
    ULONG STDMETHODCALLTYPE AddRef() override { return ++refs; }
    ULONG STDMETHODCALLTYPE Release() override { auto n=--refs; if (!n) { ++releases; delete this; } return n; }
    ASIOBool init(void*) override { return ASIOTrue; }
    void getDriverName(char* s) override { strcpy_s(s,32,"Test"); }
    long getDriverVersion() override { return 1; }
    void getErrorMessage(char* s) override { strcpy_s(s,124,"Test error"); }
    ASIOError start() override {
        running=true;
        if(slowStart) { Sleep(500);callbacks.bufferSwitch(0,ASIOTrue); }
        return ASE_OK;
    }
    ASIOError stop() override { running=false; ++stops; return failStop ? ASE_HWMalfunction : ASE_OK; }
    ASIOError getChannels(long* i,long* o) override { *i=0;*o=32;return ASE_OK; }
    ASIOError getLatencies(long* i,long* o) override { *i=*o=0;return ASE_OK; }
    ASIOError getBufferSize(long* a,long* b,long* p,long* g) override { *a=64;*b=256;*p=preferred;*g=64;return ASE_OK; }
    ASIOError canSampleRate(double r) override { return (r==44100||(r==48000&&allow48k)||r==96000||r==192000)?ASE_OK:ASE_NoClock; }
    ASIOError getSampleRate(double* r) override { *r=driverRate;return ASE_OK; }
    ASIOError setSampleRate(double r) override {if(canSampleRate(r)!=ASE_OK)return ASE_NoClock;driverRate=r;return ASE_OK;}
    ASIOError getClockSources(ASIOClockSource*,long* n) override { *n=0;return ASE_OK; }
    ASIOError setClockSource(long) override { return ASE_NotPresent; }
    ASIOError getSamplePosition(ASIOSamples*,ASIOTimeStamp*) override { return ASE_NotPresent; }
    ASIOError getChannelInfo(ASIOChannelInfo* i) override { i->type=driverSampleType;return ASE_OK; }
    ASIOError createBuffers(ASIOBufferInfo* out,long n,long size,ASIOCallbacks* cb) override {
        if (failCreate) return ASE_InvalidMode;
        callbacks=*cb; memory.assign(n*2,std::vector<float>(size,123));
        for(long c=0;c<n;++c) for(int half=0;half<2;++half) out[c].buffers[half]=memory[c*2+half].data();
        buffers.assign(out,out+n);
        if (earlyResetOnCreate) {
            earlyResetOnCreate=false;
            driverRate=earlyResetRate;
            callbacks.asioMessage(kAsioResetRequest,0,nullptr,nullptr);
            callbacks.sampleRateDidChange(earlyResetRate);
        }
        return ASE_OK;
    }
    ASIOError disposeBuffers() override { Expect(!running,"dispose while started"); ++disposes; return ASE_OK; }
    ASIOError controlPanel() override { return ASE_OK; }
    ASIOError future(long,void*) override { return ASE_NotPresent; }
    ASIOError outputReady() override { return ASE_OK; }
    void Tick(int index=0) { Expect(running,"callback without start"); callbacks.bufferSwitch(index,ASIOTrue); }
};
FakeDriver* current=nullptr;
}
namespace spatial {
IASIO* MakeTestAsioDriver() { ++opens; return current=new FakeDriver; }
std::uint64_t TestAsioClockNs(){return testClockNs;}
}
