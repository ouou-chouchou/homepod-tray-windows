// SPDX-License-Identifier: Apache-2.0
#include "local_output.h"
#include "common.h"
#include "devices.h"
#include <audioclient.h>
#include <avrt.h>
#include <wrl/client.h>
#include <algorithm>
#include <chrono>
#include <stdexcept>
#include <vector>

using Microsoft::WRL::ComPtr;
using Clock = std::chrono::steady_clock;
using namespace std::chrono_literals;

namespace hp {
namespace {
constexpr size_t kRate = 44100;
constexpr size_t kPrime = kRate / 10;          // start after 100 ms queued
constexpr size_t kHigh = kRate * 3 / 10;       // trim when above 300 ms
constexpr size_t kTrimTo = kRate * 15 / 100;   // ... down to 150 ms

void check(HRESULT hr, const char* what) {
    if (FAILED(hr)) throw std::runtime_error(std::string(what) + "（" + hresultText(hr) + "）");
}
}  // namespace

LocalOutput::LocalOutput(PcmRing* ring, std::string cableKeyword)
    : ring_(ring), cable_(std::move(cableKeyword)), wake_(CreateEventW(nullptr, FALSE, FALSE, nullptr)) {}

LocalOutput::~LocalOutput() {
    stop();
    if (wake_) CloseHandle(wake_);
}

void LocalOutput::start() {
    stop();
    stop_ = false;
    worker_ = std::thread([this] { run(); });
}

void LocalOutput::stop() {
    stop_ = true;
    if (wake_) SetEvent(wake_);
    if (worker_.joinable()) worker_.join();
}

std::string LocalOutput::problem() const {
    std::lock_guard lock(mutex_);
    return problem_;
}

void LocalOutput::setProblem(const std::string& text) {
    std::lock_guard lock(mutex_);
    if (problem_ != text && !text.empty()) logLine("local output: " + text);
    problem_ = text;
}

void LocalOutput::run() {
    const HRESULT com = CoInitializeEx(nullptr, COINIT_MULTITHREADED);
    DWORD taskIndex = 0;
    HANDLE mmcss = AvSetMmThreadCharacteristicsW(L"Audio", &taskIndex);
    std::vector<int16_t> scratch;

    while (!stop_) {
        HANDLE event = CreateEventW(nullptr, FALSE, FALSE, nullptr);
        try {
            if (!event) throw std::runtime_error("无法创建本机播放事件");
            auto enumerator = deviceEnumerator();
            ComPtr<IMMDevice> device;
            check(enumerator->GetDefaultAudioEndpoint(eRender, eConsole, &device), "找不到默认播放设备");
            const std::string name = endpointName(device.Get());
            if (icontains(name, cable_))
                throw std::runtime_error("系统默认输出是虚拟声卡“" + name + "”，已跳过本机播放（否则会形成回环）");
            LPWSTR rawId = nullptr;
            std::wstring id;
            if (SUCCEEDED(device->GetId(&rawId))) { id = rawId; CoTaskMemFree(rawId); }

            ComPtr<IAudioClient> client;
            check(device->Activate(__uuidof(IAudioClient), CLSCTX_ALL, nullptr,
                                   reinterpret_cast<void**>(client.GetAddressOf())),
                  "打开本机播放设备");
            WAVEFORMATEX f{};
            f.wFormatTag = WAVE_FORMAT_PCM;
            f.nChannels = 2;
            f.nSamplesPerSec = DWORD(kRate);
            f.wBitsPerSample = 16;
            f.nBlockAlign = 4;
            f.nAvgBytesPerSec = DWORD(kRate * 4);
            check(client->Initialize(AUDCLNT_SHAREMODE_SHARED,
                                     AUDCLNT_STREAMFLAGS_EVENTCALLBACK | AUDCLNT_STREAMFLAGS_AUTOCONVERTPCM |
                                         AUDCLNT_STREAMFLAGS_SRC_DEFAULT_QUALITY,
                                     1'000'000, 0, &f, nullptr),
                  "初始化本机播放");
            check(client->SetEventHandle(event), "设置本机播放事件");
            UINT32 capacity = 0;
            check(client->GetBufferSize(&capacity), "本机播放缓冲");
            ComPtr<IAudioRenderClient> render;
            check(client->GetService(IID_PPV_ARGS(&render)), "本机播放服务");
            logLine("local output: ready on '" + name + "'");
            setProblem({});

            bool primed = false;
            bool started = false;
            bool fadeNext = false;
            auto nextDeviceCheck = Clock::now() + 2s;
            HANDLE waits[2] = {wake_, event};
            while (!stop_) {
                if (started) WaitForMultipleObjects(2, waits, FALSE, 200);
                else WaitForSingleObject(wake_, 40);   // idle: avoid 100 Hz WASAPI wakeups
                if (stop_) break;

                size_t avail = ring_->availableRead() / 2;
                if (avail > kHigh) {   // drifted ahead: drop the excess and fade back in
                    scratch.resize((avail - kTrimTo) * 2);
                    ring_->tryPop(scratch);
                    avail = kTrimTo;
                    fadeNext = true;
                }
                if (!primed && avail >= kPrime) {
                    primed = true;
                    fadeNext = true;
                }
                if (primed && !started) {
                    // Per WASAPI event-driven render docs, fill buffer before Start().
                    const size_t initial = std::min<size_t>(capacity, avail);
                    BYTE* out = nullptr;
                    check(render->GetBuffer(UINT32(initial), &out), "本机播放预填");
                    auto* pcm = reinterpret_cast<int16_t*>(out);
                    ring_->tryPop(std::span<int16_t>(pcm, initial * 2));
                    if (fadeNext) {
                        const size_t fade = std::min<size_t>(initial, 64);
                        for (size_t i = 0; i < fade; ++i)
                            for (size_t c = 0; c < 2; ++c)
                                pcm[i * 2 + c] = int16_t(double(pcm[i * 2 + c]) * double(i + 1) / double(fade));
                        fadeNext = false;
                    }
                    check(render->ReleaseBuffer(UINT32(initial), 0), "本机播放预填提交");
                    check(client->Start(), "启动本机播放");
                    started = true;
                } else if (started) {
                    UINT32 padding = 0;
                    check(client->GetCurrentPadding(&padding), "本机播放状态");
                    const size_t room = capacity - padding;
                    const size_t take = primed ? std::min(room, avail) : 0;
                    if (take > 0) {
                        BYTE* out = nullptr;
                        check(render->GetBuffer(UINT32(take), &out), "本机播放写入");
                        auto* pcm = reinterpret_cast<int16_t*>(out);
                        ring_->tryPop(std::span<int16_t>(pcm, take * 2));
                        if (fadeNext) {
                            const size_t fade = std::min<size_t>(take, 64);
                            for (size_t i = 0; i < fade; ++i)
                                for (size_t c = 0; c < 2; ++c)
                                    pcm[i * 2 + c] = int16_t(double(pcm[i * 2 + c]) * double(i + 1) / double(fade));
                            fadeNext = false;
                        }
                        check(render->ReleaseBuffer(UINT32(take), 0), "本机播放提交");
                    } else if (avail == 0) {
                        primed = false;
                        if (padding == 0) {
                            client->Stop();
                            client->Reset();
                            started = false;
                        }
                    }
                }
                if (Clock::now() >= nextDeviceCheck) {   // follow a changed default device
                    nextDeviceCheck = Clock::now() + 2s;
                    ComPtr<IMMDevice> current;
                    LPWSTR currentId = nullptr;
                    if (SUCCEEDED(enumerator->GetDefaultAudioEndpoint(eRender, eConsole, &current)) &&
                        SUCCEEDED(current->GetId(&currentId))) {
                        const bool changed = id != currentId;
                        CoTaskMemFree(currentId);
                        if (changed) { logLine("local output: default device changed"); break; }
                    }
                }
            }
            if (started) client->Stop();
        } catch (const std::exception& e) {
            setProblem(e.what());
            WaitForSingleObject(wake_, 3000);
        }
        if (event) CloseHandle(event);
    }
    if (mmcss) AvRevertMmThreadCharacteristics(mmcss);
    if (SUCCEEDED(com)) CoUninitialize();
}

}  // namespace hp
