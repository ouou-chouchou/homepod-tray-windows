// SPDX-License-Identifier: Apache-2.0
#include "engine.h"
#include "common.h"
#include "devices.h"
#include "raop_loop.h"
#include "raop_sender.h"
#include <windows.h>
#include <timeapi.h>
#include <algorithm>
#include <cmath>
#include <cstdlib>
#include <map>

using Clock = std::chrono::steady_clock;
using namespace std::chrono_literals;

namespace hp {
namespace {

constexpr int kMaxAttempts = 6;
constexpr int kBackoffSeconds[kMaxAttempts] = {2, 3, 5, 10, 20, 30};
constexpr double kWireRate = 44100.0;
constexpr auto kFeedbackTimeout = 6000ms;
constexpr auto kVolumeThrottle = 80ms;

std::string computerName() {
    wchar_t name[MAX_COMPUTERNAME_LENGTH + 1];
    DWORD size = DWORD(std::size(name));
    if (!GetComputerNameW(name, &size)) return {};
    std::string out;
    for (DWORD i = 0; i < size; ++i)   // keep the AirPlay identity plain ASCII
        if (name[i] > 0x20 && name[i] < 0x7F) out += char(name[i]);
    return out;
}

int envInt(const char* name, int fallback) {
    char value[32] = {};
    if (!GetEnvironmentVariableA(name, value, sizeof(value))) return fallback;
    char* end = nullptr;
    const long v = std::strtol(value, &end, 10);
    return end && end != value ? int(v) : fallback;
}

LatencyPreset effectiveLatency(LatencyMode mode) {
    LatencyPreset p = latencyPreset(mode);
    const int envLocal = envInt("HOMEPODTRAY_LOCAL_BUFFER_MS", -1);
    if (envLocal > 0) p.localBufferMs = std::clamp(envLocal, 10, 500);
    const int envProto = envInt("HOMEPODTRAY_PROTOCOL_LATENCY_MS", -1);
    if (envProto > 0) {
        p.protocolLatencyMs = std::clamp(envProto, 10, 2000);
        p.protocolMinMs = std::min(p.protocolMinMs, p.protocolLatencyMs);
        p.protocolMaxMs = std::max(p.protocolMaxMs, p.protocolLatencyMs);
    }
    return p;
}

struct HighResTimer {
    HighResTimer() { timeBeginPeriod(1); }
    ~HighResTimer() { timeEndPeriod(1); }
};

}  // namespace

std::string classifyFailure(const std::string& raw, FailureKind& kind) {
    const std::string l = lower(raw);
    kind = FailureKind::Network;
    if (l.find("closed by the device") != std::string::npos) {
        kind = FailureKind::ClosedByDevice;
        return "HomePod 结束了本次投射（可能已被手机或其它设备接管）";
    }
    if (l.find("keep-alive timeout") != std::string::npos || l.find("/feedback") != std::string::npos)
        return "HomePod 无响应（保活超时）";
    if (l.find("event channel") != std::string::npos)
        return "与 HomePod 的事件通道连接异常";
    // Control-channel AEAD decrypt mismatch is a transient stream error, NOT a pairing/access denial.
    if (l.find("encrypted control channel authentication") != std::string::npos)
        return "加密控制通道校验异常";
    if (l.find("refused") != std::string::npos || l.find("10061") != std::string::npos)
        return "HomePod 拒绝连接（请确认 IP 正确、HomePod 在线）";
    if (l.find("timed out") != std::string::npos || l.find("timeout") != std::string::npos ||
        l.find("10060") != std::string::npos)
        return "连接 HomePod 超时";
    if (l.find("unreachable") != std::string::npos || l.find("10051") != std::string::npos ||
        l.find("10065") != std::string::npos || l.find("10050") != std::string::npos)
        return "网络不可达（电脑与 HomePod 是否在同一局域网？）";
    if (l.find("bind") != std::string::npos || l.find("10048") != std::string::npos ||
        l.find("10049") != std::string::npos)
        return "无法打开本机网络端口";
    if (l.find("pollhup") != std::string::npos || l.find("socket") != std::string::npos ||
        l.find("reset") != std::string::npos || l.find("pollerr") != std::string::npos ||
        l.find("10054") != std::string::npos || l.find("10053") != std::string::npos ||
        l.find("10058") != std::string::npos || l.find("send failed") != std::string::npos ||
        l.find("winsock error") != std::string::npos)
        return "与 HomePod 的网络连接中断";
    if (l.find("pair") != std::string::npos || l.find("403") != std::string::npos ||
        l.find("470") != std::string::npos || l.find("password") != std::string::npos ||
        l.find("pin") != std::string::npos || l.find("auth") != std::string::npos) {
        kind = FailureKind::Fatal;
        return "HomePod 拒绝了配对。请在“家庭”App → 家庭设置 → 扬声器与电视，把“允许访问”设为“所有人”或“同一网络上的任何人”";
    }
    return raw.empty() ? std::string("连接中断") : raw;
}

Engine::Engine() = default;

Engine::~Engine() { stop(); }

void Engine::start(const Config& config) {
    stop();
    stop_ = false;
    userStop_ = false;
    running_ = true;
    volume_ = config.volume;
    {
        std::lock_guard lock(mutex_);
        apps_ = config.apps;
        monitorWarnings_.clear();
        status_ = {};
        status_.output = config.output;
    }
    worker_ = std::thread([this, config] { session(config); });
}

void Engine::requestStop() {
    {
        std::lock_guard lock(waitMutex_);
        userStop_ = true;
        stop_ = true;
    }
    waitCv_.notify_all();
    if (running_) {
        std::lock_guard lock(mutex_);
        if (status_.state != EngineStatus::State::Error) {
            status_.headline = "正在断开…";
            status_.detail.clear();
        }
    }
}

void Engine::stop() {
    {
        std::lock_guard lock(waitMutex_);
        userStop_ = true;
        stop_ = true;
    }
    waitCv_.notify_all();
    const bool wasRunning = worker_.joinable();
    if (wasRunning) worker_.join();
    running_ = false;
    if (wasRunning) {
        std::lock_guard lock(mutex_);
        if (status_.state != EngineStatus::State::Error) {
            status_ = {};
            status_.headline = "已断开";
            status_.detail = "手动断开后不会自动重连，也不会抢占 HomePod。";
        }
    }
}

void Engine::setApps(const std::vector<std::string>& apps) {
    std::lock_guard lock(mutex_);
    apps_ = apps;
}

bool Engine::waitFor(std::chrono::milliseconds duration) {
    std::unique_lock lock(waitMutex_);
    return !waitCv_.wait_for(lock, duration, [this] { return stop_.load(); });
}

void Engine::publish(EngineStatus::State state, const std::string& headline, const std::string& detail) {
    std::lock_guard lock(mutex_);
    status_.state = state;
    status_.headline = headline;
    status_.detail = detail;
}

EngineStatus Engine::status() const {
    std::lock_guard lock(mutex_);
    EngineStatus s = status_;
    s.warnings = monitorWarnings_;
    if (capture_) {
        const auto c = capture_->stats();
        s.ppm = c.adjustPpm;
        s.droppedFrames = c.droppedFrames;
        s.format = c.formats;
        if (const auto p = capture_->problem(); !p.empty()) s.warnings.insert(s.warnings.begin(), p);
    }
    if (local_) {
        if (const auto p = local_->problem(); !p.empty()) s.warnings.push_back(p);
    }
    return s;
}

void Engine::session(Config config) {
    const bool network = config.output != Output::LocalOnly;
    const bool local = config.output != Output::HomePodOnly;
    const LatencyPreset latency = effectiveLatency(config.latency);
    {
        std::lock_guard lock(mutex_);
        status_.localBufferMs = latency.localBufferMs;
        status_.protocolLatencyMs = latency.protocolLatencyMs;
    }
    logLine("session start: source=" + std::string(config.source == Source::Apps ? "apps" : "cable-record") +
            " output=" + std::to_string(int(config.output)) + " receiver=" + config.receiverIp + ":" +
            std::to_string(config.port) + " cable=" + config.cable +
            " local_buf_ms=" + std::to_string(latency.localBufferMs) +
            " proto_latency_ms=" + std::to_string(latency.protocolLatencyMs));

    PcmRing netRing(size_t(kWireRate * 2 * 1.2));   // ~1.5 s after power-of-two rounding
    PcmRing localRing(size_t(kWireRate * 2 * 0.6));
    Capture capture(&netRing, local ? &localRing : nullptr);
    std::unique_ptr<LocalOutput> localOut;
    if (local) localOut = std::make_unique<LocalOutput>(&localRing, config.cable);
    {
        std::lock_guard lock(mutex_);
        capture_ = &capture;
        local_ = localOut.get();
    }
    capture.setNetworkEnabled(network);
    capture.start(config.source, config.cable, double(latency.localBufferMs) / 1000.0);
    if (localOut) localOut->start();
    std::thread monitorThread([this, config, &capture] { monitor(config, &capture); });

    if (network) {
        this->network(config, latency, netRing, capture);
    } else {
        while (waitFor(500ms)) {
            const bool flowing = capture.flowing();
            publish(flowing ? EngineStatus::State::Streaming : EngineStatus::State::Waiting,
                    flowing ? "正在本机播放" : "等待所选应用出声", "当前为“仅电脑默认输出”模式，不连接 HomePod。");
        }
    }

    {   // make monitor exit (it also watches stop_)
        std::lock_guard lock(waitMutex_);
        stop_ = true;
    }
    waitCv_.notify_all();
    monitorThread.join();
    if (localOut) localOut->stop();
    capture.stop();
    {
        std::lock_guard lock(mutex_);
        capture_ = nullptr;
        local_ = nullptr;
        if (userStop_ && status_.state != EngineStatus::State::Error) {
            status_ = {};
            status_.headline = "已断开";
            status_.detail = "手动断开后不会自动重连，也不会抢占 HomePod。";
        }
    }
    running_ = false;
    logLine("session end");
}

void Engine::network(const Config& config, const LatencyPreset& latency, PcmRing& ring, Capture& capture) {
    HighResTimer highResTimer;   // keep WSAPoll / 8 ms pacer accurate even on an idle Windows system
    int attempt = 0;
    int reconnects = 0;
    const std::string receiverLabel = config.receiverName.empty() ? std::string("HomePod") : config.receiverName;
    std::string identityName = "HomePodTray";
    if (const auto pc = computerName(); !pc.empty()) identityName += " (" + pc + ")";
    const size_t prebufferFrames = size_t(std::llround(kWireRate * double(latency.localBufferMs) / 1000.0));
    const uint32_t protoFrames = uint32_t(std::llround(kWireRate * double(latency.protocolLatencyMs) / 1000.0));
    const uint32_t protoMinFrames = uint32_t(std::llround(kWireRate * double(latency.protocolMinMs) / 1000.0));
    const uint32_t protoMaxFrames = uint32_t(std::llround(kWireRate * double(latency.protocolMaxMs) / 1000.0));

    while (!stop_) {
        // Never start a session with stale audio from before a disconnect.
        if (const size_t stale = ring.availableRead()) {
            std::vector<int16_t> sink(stale);
            ring.tryPop(sink);
        }
        fxchain::RaopLoop loop;
        bool launched = false, failed = false, pin = false;
        std::string failure;
        fxchain::RaopEvents events;
        // A socket failure is logged by the sender ("RAOP error, ...") right
        // before `closed` fires; only a close without such an error is a
        // clean close by the HomePod (another device took over).
        std::string lastSenderError;
        events.launched = [&](bool ok, const std::string& error) {
            if (ok) launched = true;
            else { failed = true; failure = error; }
        };
        events.closed = [&] {
            failed = true;
            if (failure.empty())
                failure = lastSenderError.empty() ? std::string("Connection closed by the device") : lastSenderError;
        };
        events.pinRequired = [&](const std::string&) {
            failed = true;
            pin = true;
            failure = "pairing requires a PIN";
        };
        fxchain::RaopSender sender(loop, events, [&](fxchain::RaopLogLevel level, const std::string& line) {
            logLine(line);
            if (level == fxchain::RaopLogLevel::Warn && line.find("RAOP error") != std::string::npos)
                lastSenderError = line;
        });
        sender.attachRing(&ring);
        sender.setInputFormat(44100);
        sender.setCaptureActive(false);
        sender.setAuth(fxchain::RaopDeviceInfo::Auth::HapTransient, true, "", "", "");
        sender.setIdentity({identityName, config.deviceId, "iPhone14,3"});
        sender.setPrebufferFrames(prebufferFrames);
        sender.setLatencyFrames(protoFrames, protoMinFrames, protoMaxFrames);
        sender.setFeedbackTimeout(kFeedbackTimeout);
        sender.setStrictEventChannel(true);
        sender.start(config.receiverIp, config.port, receiverLabel);
        int sentVolume = volume_;
        sender.setVolume(sentVolume);
        if (attempt == 0)
            publish(EngineStatus::State::Connecting, "正在连接 " + receiverLabel, config.receiverIp);
        else
            publish(EngineStatus::State::Reconnecting, "正在重连 " + receiverLabel,
                    "第 " + std::to_string(attempt) + "/" + std::to_string(kMaxAttempts) + " 次重连");

        Clock::time_point connectedAt{};
        Clock::time_point lastVolumeSent{};
        bool volumeEchoed = false, timingNoted = false;
        // Test hook: HOMEPODTRAY_INJECT_DROP=<seconds> simulates one control
        // socket failure on the first attempt (exercises the reconnect path).
        static const int injectDrop = [] {
            char value[16] = {};
            return GetEnvironmentVariableA("HOMEPODTRAY_INJECT_DROP", value, sizeof(value)) ? atoi(value) : 0;
        }();
        bool injected = injectDrop <= 0 || reconnects > 0;
        auto nextStatus = Clock::now();
        auto nextLog = Clock::now() + 10s;
        while (!stop_ && !failed) {
            loop.pump(sender, 5ms);
            if (failed) break;
            const auto now = Clock::now();
            const bool flowing = capture.flowing();
            sender.setCaptureActive(flowing);
            capture.setNetworkPlaying(launched && sender.playbackPrimed());
            if (launched && connectedAt == Clock::time_point{}) {
                connectedAt = now;
                // Audio captured during the handshake would add ~0.5 s of
                // latency that the drift controller then has to bleed off
                // slowly; start from an empty ring and prime 200 ms afresh.
                if (const size_t backlog = ring.availableRead()) {
                    std::vector<int16_t> sink(backlog);
                    ring.tryPop(sink);
                }
                logLine("streaming to " + config.receiverIp + " (attempt " + std::to_string(attempt) + ")");
            }
            if (launched) {
                if (!injected && now - connectedAt > std::chrono::seconds(injectDrop)) {
                    injected = true;
                    logLine("test hook: injecting a control socket failure");
                    sender.onTcpClosed(fxchain::RaopTcp::Control, "injected test fault: socket error");
                    if (failed) break;
                }
                const int wanted = volume_;
                // Some receivers ignore the volume sent during set-up; repeat it once.
                // Throttle slider drags so we don't flood the encrypted control channel.
                if (!volumeEchoed && now - connectedAt > 1500ms) {
                    sender.setVolume(wanted);
                    sentVolume = wanted;
                    lastVolumeSent = now;
                    volumeEchoed = true;
                } else if (wanted != sentVolume &&
                           (lastVolumeSent == Clock::time_point{} || now - lastVolumeSent >= kVolumeThrottle)) {
                    sender.setVolume(wanted);
                    sentVolume = wanted;
                    lastVolumeSent = now;
                }
            }
            if (now >= nextStatus) {
                nextStatus = now + 400ms;
                const auto st = sender.audioStats();
                const double bufferMs = double(ring.availableRead()) / 2.0 / kWireRate * 1000.0;
                {
                    std::lock_guard lock(mutex_);
                    status_.bufferMs = bufferMs;
                    status_.underflows = st.activeUnderflows;
                    status_.retransmits = st.retransmitRequests;
                    status_.reconnects = reconnects;
                }
                if (!launched) {
                    // still handshaking; keep the connecting text
                } else if (!flowing) {
                    publish(EngineStatus::State::Waiting, "已连接 " + receiverLabel,
                            config.source == Source::Apps ? "等待所选应用播放声音" : "等待虚拟声卡出现声音");
                } else if (!sender.playbackPrimed()) {
                    publish(EngineStatus::State::Streaming, "正在缓冲…", "已连接 " + receiverLabel);
                } else {
                    publish(EngineStatus::State::Streaming, "正在投射到 " + receiverLabel, config.receiverIp);
                }
                if (launched && !timingNoted && now - connectedAt > 20s) {
                    timingNoted = true;
                    if (st.timingRequests == 0)
                        logLine("note: no NTP timing request received from the receiver in 20 s "
                                "(inbound UDP may be blocked by a firewall)");
                }
            }
            if (now >= nextLog) {
                nextLog = now + 10s;
                const auto st = sender.audioStats();
                const auto cs = capture.stats();
                const std::string peakText = cs.peakDbfs <= -140.0 ? std::string("-inf") : fmt1(cs.peakDbfs);
                logLine("stats buffer_ms=" + fmt1(double(ring.availableRead()) / 2.0 / kWireRate * 1000.0) +
                        " drift_ppm=" + fmt1(cs.adjustPpm) + " peak_dbfs=" + peakText +
                        " flowing=" + std::to_string(flowing) +
                        " sources=" + std::to_string(cs.liveSources) + "/" + std::to_string(cs.sources) +
                        " underflows=" + std::to_string(st.activeUnderflows) +
                        " padded=" + std::to_string(st.activePaddedFrames) +
                        " dropped=" + std::to_string(cs.droppedFrames) +
                        " discontinuities=" + std::to_string(cs.discontinuities) +
                        " retransmit=" + std::to_string(st.retransmitRequests) + "/" +
                        std::to_string(st.retransmitMissed) + " timing_rx=" + std::to_string(st.timingRequests) +
                        " event_rx=" + std::to_string(st.eventRequests) +
                        " fb_rx=" + std::to_string(st.feedbackReplies) +
                        " ctrl_reply_ms=" + std::to_string(sender.lastControlReplyAgeMs()) +
                        " udp_errors=" + std::to_string(loop.udpSendErrors()));
            }
        }
        capture.setNetworkPlaying(false);
        if (stop_) {
            sender.stop();   // TEARDOWN flushed synchronously
            break;
        }

        const auto streamed = launched ? Clock::now() - connectedAt : Clock::duration{};
        FailureKind kind = FailureKind::Network;
        std::string reason = pin ? std::string("HomePod 要求输入 PIN 配对。请在“家庭”App → 家庭设置 → 扬声器与电视，"
                                               "把“允许访问”设为“所有人”或“同一网络上的任何人”")
                                 : classifyFailure(failure.empty() ? lastSenderError : failure, kind);
        if (pin) kind = FailureKind::Fatal;
        logLine("session failure after " + std::to_string(std::chrono::duration_cast<std::chrono::seconds>(streamed).count()) +
                " s: " + failure + " / " + lastSenderError);

        if (kind != FailureKind::Network || !config.autoReconnect) {
            publish(EngineStatus::State::Error, kind == FailureKind::ClosedByDevice ? "HomePod 已结束投射" : "连接失败",
                    reason + (kind == FailureKind::Network ? "。可点“连接”重试。" : "。"));
            break;
        }
        if (streamed >= 60s) attempt = 0;   // a long healthy session earns a fresh budget
        ++attempt;
        if (attempt > kMaxAttempts) {
            publish(EngineStatus::State::Error, "重连失败", reason + "。已连续重试 " + std::to_string(kMaxAttempts) +
                                                              " 次，请检查网络后点“连接”。");
            break;
        }
        ++reconnects;
        const int delay = kBackoffSeconds[attempt - 1];
        publish(EngineStatus::State::Reconnecting, "连接中断，" + std::to_string(delay) + " 秒后自动重连",
                reason + "（第 " + std::to_string(attempt) + "/" + std::to_string(kMaxAttempts) + " 次）");
        {
            std::lock_guard lock(mutex_);
            status_.reconnects = reconnects;
        }
        if (!waitFor(std::chrono::seconds(delay))) break;
    }
}

void Engine::monitor(Config config, Capture* capture) {
    const HRESULT com = CoInitializeEx(nullptr, COINIT_MULTITHREADED);
    std::map<std::string, bool> logged;
    do {
        std::vector<std::string> apps;
        {
            std::lock_guard lock(mutex_);
            apps = apps_;
        }
        std::vector<std::string> warnings;
        try {
            if (config.source == Source::Apps) {
                if (!processLoopbackSupported())
                    warnings.push_back("当前 Windows 版本不支持按应用采集（需要 Windows 11），请改用“虚拟声卡录音”来源");
                std::vector<Capture::Target> targets;
                for (DWORD pid : appProcessRoots(apps)) targets.push_back({pid, processExeName(pid)});
                capture->setTargets(targets);
                if (apps.empty()) warnings.push_back("还没有勾选任何应用，不会投射声音");
                else if (targets.empty()) warnings.push_back("勾选的应用都没有在运行");
                if (config.output == Output::HomePodOnly) {
                    // Selected apps playing to a real device are also heard locally.
                    std::map<std::string, std::string> shown;
                    for (const auto& s : listAppSessions())
                        if (s.active && containsApp(apps, s.exe) && !icontains(s.endpoint, config.cable))
                            shown.emplace(s.exe, s.endpoint);
                    for (const auto& [exe, endpoint] : shown)
                        warnings.push_back(exe + " 正在从“" + endpoint + "”出声，电脑也会响。"
                                           "如只想在 HomePod 播放，请在“音量合成器”中把它的输出设为 CABLE Input");
                }
            }
        } catch (const std::exception& e) {
            warnings.push_back(e.what());
        }
        for (const auto& w : warnings)
            if (!logged[w]) { logged[w] = true; logLine("warning: " + w); }
        std::lock_guard lock(mutex_);
        monitorWarnings_ = std::move(warnings);
    } while (waitFor(2s));
    if (SUCCEEDED(com)) CoUninitialize();
}

}  // namespace hp
