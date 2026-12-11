// SPDX-License-Identifier: Apache-2.0
#include "capture.h"
#include "common.h"
#include "devices.h"
#include "dsp.h"
#include <audioclient.h>
#include <audioclientactivationparams.h>
#include <avrt.h>
#include <ksmedia.h>
#include <mmreg.h>
#include <wrl/client.h>
#include <wrl/implements.h>
#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstring>
#include <map>
#include <stdexcept>

using Microsoft::WRL::ComPtr;
using Clock = std::chrono::steady_clock;
using namespace std::chrono_literals;

namespace hp {
namespace {

constexpr double kWireRate = 44100.0;
constexpr REFERENCE_TIME kBufferHns = 2'000'000;            // 200 ms WASAPI buffer
constexpr auto kLiveWindow = 80ms;                          // source counts as live
constexpr size_t kMixSlackFrames = size_t(kWireRate * 0.025); // 25 ms multi-source alignment cap
constexpr size_t kMaxSourceBacklog = size_t(kWireRate * 0.3);

void check(HRESULT hr, const char* what) {
    if (FAILED(hr)) throw std::runtime_error(std::string(what) + "（" + hresultText(hr) + "）");
}

struct Format {
    unsigned rate = 0, channels = 0, bits = 0, block = 0;
    bool floating = false;
    std::string text() const {
        return std::to_string(rate) + "Hz " + (floating ? "float" : std::to_string(bits) + "bit") + " " +
               std::to_string(channels) + "ch";
    }
};

Format parseFormat(const WAVEFORMATEX* f) {
    Format out;
    out.rate = f->nSamplesPerSec;
    out.channels = f->nChannels;
    out.bits = f->wBitsPerSample;
    out.block = f->nBlockAlign;
    bool pcm = f->wFormatTag == WAVE_FORMAT_PCM;
    out.floating = f->wFormatTag == WAVE_FORMAT_IEEE_FLOAT;
    if (f->wFormatTag == WAVE_FORMAT_EXTENSIBLE && f->cbSize >= 22) {
        const auto* ext = reinterpret_cast<const WAVEFORMATEXTENSIBLE*>(f);
        out.floating = IsEqualGUID(ext->SubFormat, KSDATAFORMAT_SUBTYPE_IEEE_FLOAT) != FALSE;
        pcm = IsEqualGUID(ext->SubFormat, KSDATAFORMAT_SUBTYPE_PCM) != FALSE;
    }
    const bool ok = out.rate >= 8000 && out.rate <= 384000 && out.channels >= 1 && out.block > 0 &&
                    ((out.floating && out.bits == 32) || (pcm && (out.bits == 16 || out.bits == 24 || out.bits == 32)));
    if (!ok) throw std::runtime_error("不支持的音频格式：" + out.text());
    return out;
}

// Converts one WASAPI packet to interleaved float stereo (with surround downmix).
void toStereo(const BYTE* data, UINT32 frames, const Format& f, bool silent, std::vector<float>& out) {
    out.assign(size_t(frames) * 2, 0.f);
    if (silent || !data) return;
    const unsigned bytes = f.bits / 8;
    const auto readSample = [&](const BYTE* frame, unsigned ch) -> float {
        const BYTE* s = frame + size_t(ch) * bytes;
        float v;
        if (f.floating) {
            std::memcpy(&v, s, 4);
        } else if (f.bits == 16) {
            int16_t n; std::memcpy(&n, s, 2); v = float(n) / 32768.f;
        } else if (f.bits == 24) {
            int32_t n = int32_t(s[0]) | (int32_t(s[1]) << 8) | (int32_t(s[2]) << 16);
            if (n & 0x800000) n |= int32_t(0xFF000000);
            v = float(n) / 8388608.f;
        } else {
            int32_t n; std::memcpy(&n, s, 4); v = float(double(n) / 2147483648.0);
        }
        return std::isfinite(v) ? v : 0.f;
    };
    constexpr float kCenterWeight = 0.70710678f;     // -3 dB ITU downmix
    constexpr float kSurroundWeight = 0.70710678f;
    for (UINT32 i = 0; i < frames; ++i) {
        const BYTE* frame = data + size_t(i) * f.block;
        float l = 0.f, r = 0.f;
        if (f.channels == 1) {
            l = r = readSample(frame, 0);
        } else if (f.channels == 2) {
            l = readSample(frame, 0);
            r = readSample(frame, 1);
        } else {
            // Standard Windows channel order: FL, FR, [FC], [LFE], BL, BR, [SL, SR]
            l = readSample(frame, 0);
            r = readSample(frame, 1);
            if (f.channels >= 3) {
                const float fc = readSample(frame, 2) * kCenterWeight;
                l += fc;
                r += fc;
            }
            if (f.channels >= 6) {   // skip LFE (ch 3); fold back/side surround pairs
                l += readSample(frame, 4) * kSurroundWeight;
                r += readSample(frame, 5) * kSurroundWeight;
                for (unsigned c = 6; c + 1 < f.channels; c += 2) {
                    l += readSample(frame, c) * kSurroundWeight;
                    r += readSample(frame, c + 1) * kSurroundWeight;
                }
            } else if (f.channels >= 4) {
                // 4ch quad (FL, FR, BL, BR) or 5ch (FL, FR, FC, BL, BR)
                const unsigned start = f.channels == 4 ? 2u : 3u;
                if (f.channels == 4) {
                    l = readSample(frame, 0) + readSample(frame, 2) * kSurroundWeight;
                    r = readSample(frame, 1) + readSample(frame, 3) * kSurroundWeight;
                } else {
                    l += readSample(frame, start) * kSurroundWeight;
                    r += readSample(frame, start + 1) * kSurroundWeight;
                }
            }
        }
        out[size_t(i) * 2 + 0] = std::clamp(l, -1.f, 1.f);
        out[size_t(i) * 2 + 1] = std::clamp(r, -1.f, 1.f);
    }
}

class ActivationHandler : public Microsoft::WRL::RuntimeClass<
                              Microsoft::WRL::RuntimeClassFlags<Microsoft::WRL::ClassicCom>, Microsoft::WRL::FtmBase,
                              IActivateAudioInterfaceCompletionHandler> {
public:
    ActivationHandler() : done(CreateEventW(nullptr, TRUE, FALSE, nullptr)) {}
    ~ActivationHandler() override { if (done) CloseHandle(done); }
    STDMETHOD(ActivateCompleted)(IActivateAudioInterfaceAsyncOperation*) override { SetEvent(done); return S_OK; }
    HANDLE done;
};

ComPtr<IAudioClient> activateProcessLoopback(DWORD pid, HANDLE cancelEvent) {
    AUDIOCLIENT_ACTIVATION_PARAMS params{};
    params.ActivationType = AUDIOCLIENT_ACTIVATION_TYPE_PROCESS_LOOPBACK;
    params.ProcessLoopbackParams.TargetProcessId = pid;
    params.ProcessLoopbackParams.ProcessLoopbackMode = PROCESS_LOOPBACK_MODE_INCLUDE_TARGET_PROCESS_TREE;
    PROPVARIANT value{};
    value.vt = VT_BLOB;
    value.blob.cbSize = sizeof(params);
    value.blob.pBlobData = reinterpret_cast<BYTE*>(&params);
    auto handler = Microsoft::WRL::Make<ActivationHandler>();
    if (!handler || !handler->done) throw std::runtime_error("无法创建采集激活事件");
    ComPtr<IActivateAudioInterfaceAsyncOperation> operation;
    check(ActivateAudioInterfaceAsync(VIRTUAL_AUDIO_DEVICE_PROCESS_LOOPBACK, __uuidof(IAudioClient), &value,
                                      handler.Get(), &operation),
          "启动按应用采集失败");
    HANDLE waits[2] = {handler->done, cancelEvent};
    const DWORD waitCount = cancelEvent ? 2 : 1;
    const DWORD waited = WaitForMultipleObjects(waitCount, waits, FALSE, 5000);
    if (waited == WAIT_OBJECT_0 + 1) throw std::runtime_error("采集激活已取消");
    if (waited != WAIT_OBJECT_0) throw std::runtime_error("按应用采集激活超时");
    HRESULT result = E_FAIL;
    ComPtr<IUnknown> unknown;
    check(operation->GetActivateResult(&result, &unknown), "按应用采集激活结果");
    check(result, "按应用采集被系统拒绝");
    ComPtr<IAudioClient> client;
    check(unknown.As(&client), "按应用采集接口");
    return client;
}

WAVEFORMATEX makeFormat(bool floating, unsigned rate) {
    WAVEFORMATEX f{};
    f.wFormatTag = floating ? WAVE_FORMAT_IEEE_FLOAT : WAVE_FORMAT_PCM;
    f.nChannels = 2;
    f.nSamplesPerSec = rate;
    f.wBitsPerSample = floating ? 32 : 16;
    f.nBlockAlign = WORD(f.nChannels * f.wBitsPerSample / 8);
    f.nAvgBytesPerSec = f.nSamplesPerSec * f.nBlockAlign;
    return f;
}

}  // namespace

struct Capture::Src {
    DWORD pid = 0;                 // 0 = endpoint capture
    std::string label;
    ComPtr<IAudioClient> client;
    ComPtr<IAudioCaptureClient> capture;
    HANDLE event = nullptr;
    Format format;
    std::unique_ptr<Resampler> resampler;
    std::vector<float> fifo;       // 44.1 kHz interleaved stereo
    size_t fifoRead = 0;           // in samples
    Clock::time_point lastPacket{};
    std::vector<float> scratch;

    ~Src() {
        if (client) client->Stop();
        if (event) CloseHandle(event);
    }
    size_t frames() const { return (fifo.size() - fifoRead) / 2; }
    void consume(size_t n) {
        fifoRead += n * 2;
        if (fifoRead > 8192 && fifoRead * 2 > fifo.size()) {
            fifo.erase(fifo.begin(), fifo.begin() + std::ptrdiff_t(fifoRead));
            fifoRead = 0;
        }
    }
    void clear() { fifo.clear(); fifoRead = 0; }

    void init(const WAVEFORMATEX* wanted, DWORD flags) {
        event = CreateEventW(nullptr, FALSE, FALSE, nullptr);
        if (!event) throw std::runtime_error("无法创建采集事件");
        check(client->Initialize(AUDCLNT_SHAREMODE_SHARED, flags | AUDCLNT_STREAMFLAGS_EVENTCALLBACK, kBufferHns, 0,
                                 wanted, nullptr),
              "初始化采集");
        format = parseFormat(wanted);
        check(client->SetEventHandle(event), "设置采集事件");
        check(client->GetService(IID_PPV_ARGS(&capture)), "获取采集服务");
        resampler = std::make_unique<Resampler>(double(format.rate), kWireRate);
        check(client->Start(), "启动采集");
        lastPacket = Clock::time_point{};   // not live until the first real packet arrives
    }

    // Returns the number of packets drained.
    uint64_t drain(double adjust, uint64_t& discontinuities) {
        resampler->setAdjust(adjust);
        uint64_t packets = 0;
        UINT32 next = 0;
        check(capture->GetNextPacketSize(&next), "读取采集数据");
        while (next > 0) {
            BYTE* data = nullptr;
            UINT32 frames = 0;
            DWORD flags = 0;
            check(capture->GetBuffer(&data, &frames, &flags, nullptr, nullptr), "读取采集缓冲");
            toStereo(data, frames, format, (flags & AUDCLNT_BUFFERFLAGS_SILENT) != 0, scratch);
            check(capture->ReleaseBuffer(frames), "释放采集缓冲");
            if (flags & AUDCLNT_BUFFERFLAGS_DATA_DISCONTINUITY) ++discontinuities;
            if (frames) {
                resampler->process(scratch.data(), frames, fifo);
                lastPacket = Clock::now();
                ++packets;
            }
            check(capture->GetNextPacketSize(&next), "读取采集数据");
        }
        return packets;
    }
};

Capture::Capture(PcmRing* network, PcmRing* local)
    : network_(network), local_(local), wake_(CreateEventW(nullptr, FALSE, FALSE, nullptr)) {}

Capture::~Capture() {
    stop();
    if (wake_) CloseHandle(wake_);
}

void Capture::start(Source source, const std::string& cableKeyword, double targetBufferSec) {
    stop();
    source_ = source;
    cable_ = cableKeyword;
    targetBufferSec_ = std::clamp(targetBufferSec, 0.01, 0.50);
    stop_ = false;
    {
        std::lock_guard lock(mutex_);
        stats_ = {};
        problem_.clear();
        targetsDirty_ = true;
    }
    worker_ = std::thread([this] { run(); });
}

void Capture::stop() {
    stop_ = true;
    if (wake_) SetEvent(wake_);
    if (worker_.joinable()) worker_.join();
    flowing_ = false;
}

void Capture::setTargets(std::vector<Target> targets) {
    std::lock_guard lock(mutex_);
    const auto key = [](const std::vector<Target>& v) {
        std::vector<DWORD> pids;
        for (const auto& t : v) pids.push_back(t.pid);
        std::sort(pids.begin(), pids.end());
        return pids;
    };
    if (key(targets) == key(targets_)) return;
    targets_ = std::move(targets);
    targetsDirty_ = true;
    if (wake_) SetEvent(wake_);
}

Capture::Stats Capture::stats() const {
    std::lock_guard lock(mutex_);
    return stats_;
}

std::string Capture::problem() const {
    std::lock_guard lock(mutex_);
    return problem_;
}

void Capture::setProblem(const std::string& text) {
    std::lock_guard lock(mutex_);
    if (problem_ != text && !text.empty()) logLine("capture: " + text);
    problem_ = text;
}

struct Capture::ReconcileState {
    std::map<DWORD, Clock::time_point> retryAt;
    std::map<DWORD, std::string> errors;
};

void Capture::reconcile(std::vector<std::unique_ptr<Src>>& sources, ReconcileState& state) {
    auto& retryAt = state.retryAt;
    auto& errors = state.errors;
    const auto now = Clock::now();
    if (source_ == Source::CableRecord) {
        if (!sources.empty()) return;
        if (retryAt.count(0) && now < retryAt[0]) return;
        try {
            auto device = findEndpoint(eCapture, cable_);
            if (!device)
                throw std::runtime_error("找不到名称含“" + cable_ + "”的录音设备（例如 CABLE Output），请确认已安装 VB-Cable");
            auto src = std::make_unique<Src>();
            src->label = endpointName(device.Get());
            check(device->Activate(__uuidof(IAudioClient), CLSCTX_ALL, nullptr,
                                   reinterpret_cast<void**>(src->client.GetAddressOf())),
                  "打开虚拟声卡录音端");
            WAVEFORMATEX* mix = nullptr;
            check(src->client->GetMixFormat(&mix), "读取虚拟声卡格式");
            struct Free { WAVEFORMATEX* p; ~Free() { CoTaskMemFree(p); } } guard{mix};
            src->init(mix, 0);
            logLine("capture: recording endpoint '" + src->label + "' " + src->format.text());
            {
                std::lock_guard lock(mutex_);
                stats_.formats = src->format.text();
            }
            setProblem({});
            sources.push_back(std::move(src));
            retryAt.erase(0);
            errors.erase(0);
        } catch (const std::exception& e) {
            setProblem(e.what());
            retryAt[0] = now + 3s;
        }
        return;
    }

    std::vector<Target> wanted;
    {
        std::lock_guard lock(mutex_);
        if (!targetsDirty_ && std::none_of(retryAt.begin(), retryAt.end(), [&](auto& r) { return now >= r.second; }))
            return;
        targetsDirty_ = false;
        wanted = targets_;
    }
    // Drop sources no longer wanted.
    sources.erase(std::remove_if(sources.begin(), sources.end(),
                                 [&](const std::unique_ptr<Src>& s) {
                                     const bool keep = std::any_of(wanted.begin(), wanted.end(),
                                                                   [&](const Target& t) { return t.pid == s->pid; });
                                     if (!keep) logLine("capture: released " + s->label);
                                     return !keep;
                                 }),
                  sources.end());
    for (auto it = retryAt.begin(); it != retryAt.end();) {
        const bool keep = std::any_of(wanted.begin(), wanted.end(), [&](const Target& t) { return t.pid == it->first; });
        if (!keep) { errors.erase(it->first); it = retryAt.erase(it); }
        else ++it;
    }

    for (const auto& t : wanted) {
        if (std::any_of(sources.begin(), sources.end(), [&](auto& s) { return s->pid == t.pid; })) {
            errors.erase(t.pid);
            continue;
        }
        if (retryAt.count(t.pid) && now < retryAt[t.pid]) continue;
        try {
            auto src = std::make_unique<Src>();
            src->pid = t.pid;
            src->label = t.exe + " (PID " + std::to_string(t.pid) + ")";
            // Process loopback has no mix format; it converts to what we ask.
            // A failed Initialize poisons the client, so activate per attempt.
            std::string lastError;
            bool ok = false;
            for (const auto& [floating, rate] : {std::pair{true, 48000u}, {false, 48000u}, {false, 44100u}}) {
                if (stop_) return;
                WAVEFORMATEX f = makeFormat(floating, rate);
                try {
                    src->client = activateProcessLoopback(t.pid, wake_);
                    src->init(&f, AUDCLNT_STREAMFLAGS_LOOPBACK | AUDCLNT_STREAMFLAGS_AUTOCONVERTPCM);
                    ok = true;
                    break;
                } catch (const std::exception& e) {
                    lastError = e.what();
                    src->capture.Reset();
                    src->client.Reset();
                    if (src->event) { CloseHandle(src->event); src->event = nullptr; }
                    if (stop_) return;
                }
            }
            if (!ok) throw std::runtime_error(lastError);
            logLine("capture: process loopback " + src->label + " " + src->format.text());
            {
                std::lock_guard lock(mutex_);
                stats_.formats = src->format.text();
            }
            sources.push_back(std::move(src));
            retryAt.erase(t.pid);
            errors.erase(t.pid);
        } catch (const std::exception& e) {
            errors[t.pid] = t.exe + "：" + e.what();
            retryAt[t.pid] = now + 5s;
        }
    }
    setProblem(errors.empty() ? std::string() : errors.begin()->second);
}

void Capture::run() {
    const HRESULT com = CoInitializeEx(nullptr, COINIT_MULTITHREADED);
    DWORD taskIndex = 0;
    HANDLE mmcss = AvSetMmThreadCharacteristicsW(L"Pro Audio", &taskIndex);
    if (!mmcss) SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_TIME_CRITICAL);

    std::vector<std::unique_ptr<Src>> sources;
    ReconcileState reconcileState;
    DriftController drift(targetBufferSec_);
    // Keep liveWindow below targetBufferSec so pausing clears flowing_ before the ring empties
    // (avoiding a false activeUnderflow count on every pause in low-latency modes).
    const auto liveWindow = std::chrono::milliseconds(std::clamp(int(targetBufferSec_ * 1000.0) - 10, 20, 80));
    const size_t mixSlack = std::min<size_t>(kMixSlackFrames, std::max<size_t>(441, size_t(kWireRate * targetBufferSec_ * 0.4)));
    std::vector<int16_t> mixed;
    auto lastUpdate = Clock::now();
    auto lastPublish = Clock::now();
    uint64_t packets = 0, discontinuities = 0, dropped = 0, errors = 0;
    float peakHold = 0.f;

    while (!stop_) {
        reconcile(sources, reconcileState);

        HANDLE handles[MAXIMUM_WAIT_OBJECTS];
        DWORD count = 0;
        handles[count++] = wake_;
        for (auto& s : sources)
            if (count < MAXIMUM_WAIT_OBJECTS) handles[count++] = s->event;
        WaitForMultipleObjects(count, handles, FALSE, sources.empty() ? 250 : 20);
        if (stop_) break;

        const auto now = Clock::now();
        const double dt = std::chrono::duration<double>(now - lastUpdate).count();
        lastUpdate = now;
        peakHold *= float(std::exp(-std::clamp(dt, 0.0, 0.5) / 2.0));   // ~2 s peak-hold decay

        // Drift control: hold the network ring around 200 ms while the
        // sender is consuming it at wire rate.
        const bool playing = networkEnabled_ && networkPlaying_;
        const double level = double(network_->availableRead()) / 2.0 / kWireRate;
        drift.update(level, dt, playing && flowing_);
        const double adjust = playing ? drift.adjust() : 1.0;

        for (auto it = sources.begin(); it != sources.end();) {
            try {
                packets += (*it)->drain(adjust, discontinuities);
                ++it;
            } catch (const std::exception& e) {
                ++errors;
                logLine("capture: " + (*it)->label + " stopped: " + e.what());
                it = sources.erase(it);
                std::lock_guard lock(mutex_);
                targetsDirty_ = true;   // recreate on the next pass
            }
        }

        // Mix: align simultaneous live sources up to mixSlack,
        // but never let a paused or sparse source stall a continuously playing one.
        const auto isLive = [&](const Src& s) {
            return s.lastPacket != Clock::time_point{} && (now - s.lastPacket < liveWindow);
        };
        int liveCount = 0;
        size_t minFrames = SIZE_MAX, maxFrames = 0;
        for (auto& s : sources) {
            if (isLive(*s)) {
                ++liveCount;
                const size_t f = s->frames();
                minFrames = std::min(minFrames, f);
                maxFrames = std::max(maxFrames, f);
            } else {
                s->clear();   // paused source: never replay stale audio
            }
        }
        size_t n = 0;
        if (liveCount == 1) {
            n = maxFrames;
        } else if (liveCount > 1) {
            if (minFrames > 0) n = minFrames;
            else if (maxFrames > mixSlack) n = maxFrames - mixSlack / 2;
        }
        if (n > 0) {
            mixed.resize(n * 2);
            for (size_t i = 0; i < n * 2; ++i) {
                float v = 0.f;
                for (auto& s : sources) {
                    if (!isLive(*s)) continue;
                    const size_t availSamples = s->frames() * 2;
                    if (i < availSamples) v += s->fifo[s->fifoRead + i];
                }
                v = std::clamp(v, -1.f, 1.f);
                peakHold = std::max(peakHold, std::abs(v));
                mixed[i] = int16_t(std::lrint(v * 32767.f));
            }
            for (auto& s : sources)
                if (isLive(*s)) s->consume(std::min(n, s->frames()));
            if (networkEnabled_) {
                // While reconnecting nobody drains the ring; that overflow is expected.
                if (!network_->tryPush(mixed) && networkPlaying_) dropped += n;
            }
            if (local_ && !local_->tryPush(mixed) && !networkEnabled_) dropped += n;
        }
        // A live source far ahead of a slower one: bound its backlog.
        for (auto& s : sources)
            if (s->frames() > kMaxSourceBacklog) {
                const size_t excess = s->frames() - kMaxSourceBacklog / 2;
                s->consume(excess);
                dropped += excess;
            }
        flowing_ = liveCount > 0;

        if (now - lastPublish > 250ms) {
            lastPublish = now;
            std::lock_guard lock(mutex_);
            stats_.packets = packets;
            stats_.discontinuities = discontinuities;
            stats_.droppedFrames = dropped;
            stats_.sourceErrors = errors;
            stats_.sources = int(sources.size());
            stats_.liveSources = liveCount;
            stats_.adjustPpm = (adjust - 1.0) * 1e6;
            stats_.peakDbfs = peakHold > 1e-7f ? 20.0 * std::log10(double(peakHold)) : -144.0;
        }
    }
    sources.clear();
    flowing_ = false;
    if (mmcss) AvRevertMmThreadCharacteristics(mmcss);
    if (SUCCEEDED(com)) CoUninitialize();
}

}  // namespace hp
