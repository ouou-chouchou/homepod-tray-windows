// SPDX-License-Identifier: Apache-2.0
// `HomePodTray.exe --selftest`: read-only diagnostics, no network session.
// Lists audio devices and sessions, runs discovery, captures each audio
// source for a few seconds while a simulated sender drains the ring at the
// AirPlay wire rate, and finally loops an inaudible test tone through the
// virtual cable to verify level and pitch end to end. Writes selftest.txt
// next to the log (and opens it unless --quiet).
#include "capture.h"
#include "common.h"
#include "config.h"
#include "devices.h"
#include "discovery.h"
#include "engine.h"
#include <windows.h>
#include <audioclient.h>
#include <shellapi.h>
#include <wrl/client.h>
#include <atomic>
#include <chrono>
#include <cmath>
#include <fstream>
#include <future>
#include <sstream>
#include <thread>

namespace hp {

namespace {
using Clock = std::chrono::steady_clock;

// Renders a quiet 1 kHz sine (-20 dBFS peak) into the virtual cable's render
// side. Nothing is audible: the cable's output only feeds recorders.
class Tone {
public:
    bool start(const std::string& cable) {
        std::promise<bool> ready;
        auto future = ready.get_future();
        worker_ = std::thread([this, cable, p = std::move(ready)]() mutable { run(cable, std::move(p)); });
        if (!future.get()) {
            stop_ = true;
            if (worker_.joinable()) worker_.join();
            return false;
        }
        return true;
    }
    ~Tone() {
        stop_ = true;
        if (worker_.joinable()) worker_.join();
    }

private:
    void run(const std::string& cable, std::promise<bool> ready) {
        const HRESULT com = CoInitializeEx(nullptr, COINIT_MULTITHREADED);
        Microsoft::WRL::ComPtr<IMMDevice> device;
        try { device = findEndpoint(eRender, cable); } catch (...) {}
        if (!device) {
            ready.set_value(false);
            if (SUCCEEDED(com)) CoUninitialize();
            return;
        }
        Microsoft::WRL::ComPtr<IAudioClient> client;
        Microsoft::WRL::ComPtr<IAudioRenderClient> render;
        WAVEFORMATEX f{};
        f.wFormatTag = WAVE_FORMAT_IEEE_FLOAT;
        f.nChannels = 2;
        f.nSamplesPerSec = 48000;
        f.wBitsPerSample = 32;
        f.nBlockAlign = 8;
        f.nAvgBytesPerSec = 48000 * 8;
        UINT32 capacity = 0;
        const bool ok = SUCCEEDED(device->Activate(__uuidof(IAudioClient), CLSCTX_ALL, nullptr,
                                                   reinterpret_cast<void**>(client.GetAddressOf()))) &&
                        SUCCEEDED(client->Initialize(AUDCLNT_SHAREMODE_SHARED,
                                                     AUDCLNT_STREAMFLAGS_AUTOCONVERTPCM | AUDCLNT_STREAMFLAGS_SRC_DEFAULT_QUALITY,
                                                     2'000'000, 0, &f, nullptr)) &&
                        SUCCEEDED(client->GetBufferSize(&capacity)) && SUCCEEDED(client->GetService(IID_PPV_ARGS(&render))) &&
                        SUCCEEDED(client->Start());
        ready.set_value(ok);
        if (ok) {
            uint64_t n = 0;
            while (!stop_) {
                UINT32 padding = 0;
                client->GetCurrentPadding(&padding);
                const UINT32 room = capacity - padding;
                BYTE* data = nullptr;
                if (room && SUCCEEDED(render->GetBuffer(room, &data))) {
                    auto* out = reinterpret_cast<float*>(data);
                    for (UINT32 i = 0; i < room; ++i, ++n)
                        out[i * 2] = out[i * 2 + 1] =
                            float(0.1 * std::sin(2 * 3.14159265358979 * 1000.0 * double(n) / 48000.0));
                    render->ReleaseBuffer(room, 0);
                }
                std::this_thread::sleep_for(std::chrono::milliseconds(10));
            }
            client->Stop();
        }
        if (SUCCEEDED(com)) CoUninitialize();
    }
    std::thread worker_;
    std::atomic<bool> stop_{false};
};

std::string runCapture(Source source, const Config& config, int seconds, DWORD forcedPid = 0) {
    std::ostringstream out;
    PcmRing ring(size_t(44100 * 2 * 1.2));
    Capture capture(&ring, nullptr);
    capture.setNetworkEnabled(true);
    capture.start(source, config.cable);
    const auto begin = Clock::now();
    auto lastTargets = Clock::time_point{};
    uint64_t popped = 0, measured = 0, underruns = 0, crossings = 0;
    double sumSquares = 0, peak = 0, minLevel = 1e9, maxLevel = 0, measuredSeconds = 0;
    bool primed = false;
    int16_t previous = 0;
    std::vector<int16_t> buffer;
    Clock::time_point start{};
    while (Clock::now() - begin < std::chrono::seconds(seconds)) {
        std::this_thread::sleep_for(std::chrono::milliseconds(8));
        const auto now = Clock::now();
        if (source == Source::Apps && now - lastTargets > std::chrono::seconds(2)) {
            lastTargets = now;
            std::vector<Capture::Target> targets;
            if (forcedPid) targets.push_back({forcedPid, "self-test tone"});
            else for (DWORD pid : appProcessRoots(config.apps)) targets.push_back({pid, processExeName(pid)});
            capture.setTargets(targets);
        }
        // Simulated sender: wire-rate consumption once 200 ms are queued.
        const size_t avail = ring.availableRead() / 2;
        if (!primed && avail >= 8820) { primed = true; popped = 0; start = now; }
        capture.setNetworkPlaying(primed);
        if (!primed) continue;
        const uint64_t due = uint64_t(std::chrono::duration<double>(now - start).count() * 44100.0);
        if (due <= popped) continue;
        const size_t want = size_t(due - popped);
        const size_t take = std::min(want, avail);
        if (take < want) ++underruns;
        buffer.resize(take * 2);
        ring.tryPop(buffer);
        popped += want;
        for (size_t i = 0; i < buffer.size(); i += 2) {   // left channel
            const int16_t v = buffer[i];
            if (previous < 0 && v >= 0) ++crossings;
            previous = v;
            const double x = v / 32768.0;
            sumSquares += x * x;
            peak = std::max(peak, std::abs(x));
            ++measured;
        }
        measuredSeconds = std::chrono::duration<double>(now - start).count();
        const double level = double(ring.availableRead()) / 2 / 44.1;
        minLevel = std::min(minLevel, level);
        maxLevel = std::max(maxLevel, level);
    }
    const auto stats = capture.stats();
    const auto problem = capture.problem();
    capture.stop();
    const double rms = measured ? std::sqrt(sumSquares / double(measured)) : 0;
    const auto db = [](double v) { return v > 0 ? fmt1(20 * std::log10(v)) : std::string("-inf"); };
    out << "  format: " << (stats.formats.empty() ? "-" : stats.formats) << "\n"
        << "  sources: " << stats.sources << " (live " << stats.liveSources << "), packets: " << stats.packets
        << ", discontinuities: " << stats.discontinuities << ", errors: " << stats.sourceErrors << "\n"
        << "  simulated sender: primed=" << (primed ? "yes" : "no") << ", underruns=" << underruns << ", ring "
        << int(minLevel < 1e8 ? minLevel : 0) << "-" << int(maxLevel) << " ms, drift correction "
        << fmt1(stats.adjustPpm) << " ppm\n"
        << "  signal: rms " << db(rms) << " dBFS, peak " << db(peak) << " dBFS, frequency "
        << (measuredSeconds > 0 ? std::to_string(int(double(crossings) / measuredSeconds + 0.5)) : std::string("-"))
        << " Hz\n";
    if (!problem.empty()) out << "  problem: " << problem << "\n";
    return out.str();
}
}  // namespace

int runSelfTest(const std::filesystem::path& dataDir, const Config& config, bool openResult) {
    std::ostringstream out;
    out << "HomePodTray v" << kAppVersion << " self test\n\n";
    try {
        out << "Render endpoints (default: " << defaultRenderName() << "):\n";
        for (const auto& e : listEndpoints(eRender)) out << "  " << e.name << "\n";
        out << "Capture endpoints:\n";
        for (const auto& e : listEndpoints(eCapture)) out << "  " << e.name << "\n";
        out << "Process loopback supported: " << (processLoopbackSupported() ? "yes" : "no") << "\n\n";
        out << "Audio sessions:\n";
        for (const auto& s : listAppSessions())
            out << "  " << s.exe << " (pid " << s.pid << ") -> " << s.endpoint << (s.active ? " [active]" : "") << "\n";
        out << "\nSelected apps:";
        for (const auto& a : config.apps) out << " " << a;
        out << "\n\nDiscovery:\n";
        for (const auto& r : discoverReceivers())
            out << "  " << r.label() << " port " << r.port << " model " << r.model << "\n";
        out << "\nCapture: selected apps (process loopback), 8 s\n" << runCapture(Source::Apps, config, 8);
        out << "\nCapture: virtual cable recording endpoint, 8 s\n" << runCapture(Source::CableRecord, config, 8);
        Tone tone;
        if (tone.start(config.cable)) {
            std::this_thread::sleep_for(std::chrono::milliseconds(300));
            out << "\nTone test (inaudible 1 kHz into the cable; expect -20 dBFS peak, -23 dBFS rms, 1000 Hz):\n";
            out << " a) process loopback of this process\n" << runCapture(Source::Apps, config, 6, GetCurrentProcessId());
            out << " b) cable recording endpoint\n" << runCapture(Source::CableRecord, config, 6);
        } else {
            out << "\nTone test skipped: no render endpoint named like '" << config.cable << "'\n";
        }
    } catch (const std::exception& e) {
        out << "\nERROR: " << e.what() << "\n";
    }
    const auto file = dataDir / L"selftest.txt";
    std::ofstream(file, std::ios::binary) << out.str();
    logLine("self test written to selftest.txt");
    if (openResult) ShellExecuteW(nullptr, L"open", file.c_str(), nullptr, nullptr, SW_SHOWNORMAL);
    return 0;
}

// `--session-test <seconds> [--cable]`: runs a real session against the
// configured receiver without UI and logs the engine status every 10 s.
int runSessionTest(Config config, int seconds, bool cableSource) {
    if (cableSource) config.source = Source::CableRecord;
    config.output = Output::HomePodOnly;
    logLine("session test: " + std::to_string(seconds) + " s, source=" + (cableSource ? "cable" : "apps"));
    Engine engine;
    engine.start(config);
    const auto begin = Clock::now();
    auto next = begin;
    while (Clock::now() - begin < std::chrono::seconds(seconds) && engine.running()) {
        std::this_thread::sleep_for(std::chrono::milliseconds(200));
        if (Clock::now() < next) continue;
        next += std::chrono::seconds(10);
        const auto s = engine.status();
        std::string w;
        for (const auto& x : s.warnings) w += " | " + x;
        logLine("session test status: " + s.headline + " / " + s.detail + w + " buffer=" + fmt1(s.bufferMs) +
                " ppm=" + fmt1(s.ppm) + " underflows=" + std::to_string(s.underflows) +
                " reconnects=" + std::to_string(s.reconnects));
    }
    const bool survived = engine.running();
    const auto s = engine.status();
    engine.stop();
    logLine(std::string("session test finished: ") + (survived ? "still running" : "ended early: " + s.headline + " / " + s.detail));
    return survived ? 0 : 2;
}

}  // namespace hp
