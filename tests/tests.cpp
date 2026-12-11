// SPDX-License-Identifier: Apache-2.0
// Unit tests for the pure parts: DSP, drift control, settings, playback gate.
#include "config.h"
#include "dsp.h"
#include "playback_gate.h"
#include "ring_buffer.h"
#include <cmath>
#include <cstdio>
#include <stdexcept>
#include <string>
#include <vector>

namespace {
int failures = 0;
void check(bool ok, const std::string& what) {
    std::printf("%s  %s\n", ok ? "[ ok ]" : "[FAIL]", what.c_str());
    if (!ok) ++failures;
}
constexpr double kPi = 3.14159265358979323846;

// Measures amplitude of a sine at `freq` and the residual (noise + distortion)
// power after subtracting the fitted sine sample by sample.
void analyse(const std::vector<float>& x, double rate, double freq, double& amplitude, double& residual) {
    const size_t skip = 2000, n = x.size() / 2 - skip * 2;
    double c = 0, s = 0;
    for (size_t i = 0; i < n; ++i) {
        const double v = x[(i + skip) * 2];
        c += v * std::cos(2 * kPi * freq * double(i) / rate);
        s += v * std::sin(2 * kPi * freq * double(i) / rate);
    }
    const double a = 2 * c / double(n), b = 2 * s / double(n);
    amplitude = std::sqrt(a * a + b * b);
    double err = 0;
    for (size_t i = 0; i < n; ++i) {
        const double fit = a * std::cos(2 * kPi * freq * double(i) / rate) + b * std::sin(2 * kPi * freq * double(i) / rate);
        const double d = x[(i + skip) * 2] - fit;
        err += d * d;
    }
    residual = err / double(n);
}

void testResampler() {
    for (double freq : {1000.0, 10000.0, 18000.0}) {
        hp::Resampler rs(48000, 44100);
        std::vector<float> in(48000 * 2), out;
        for (size_t i = 0; i < 48000; ++i)
            in[i * 2] = in[i * 2 + 1] = float(0.5 * std::sin(2 * kPi * freq * double(i) / 48000));
        for (size_t off = 0; off < 48000; off += 480) rs.process(&in[off * 2], 480, out);   // 10 ms packets
        double amp, residual;
        analyse(out, 44100, freq, amp, residual);
        check(std::abs(double(out.size() / 2) - 44100) < 40,
              "48k->44.1k frame count at " + std::to_string(int(freq)) + " Hz");
        check(std::abs(amp - 0.5) < 0.012,   // within 0.2 dB
              "passband gain flat at " + std::to_string(int(freq)) + " Hz (amp=" + std::to_string(amp) + ")");
        const double db = 10 * std::log10(std::max(residual, 1e-20) / (amp * amp / 2));
        check(db < -70, "noise + distortion below -70 dB at " + std::to_string(int(freq)) +
                            " Hz (" + std::to_string(int(db)) + " dB)");
    }
    {   // content above the new Nyquist must be removed, not aliased
        hp::Resampler rs(48000, 44100);
        std::vector<float> in(48000 * 2), out;
        for (size_t i = 0; i < 48000; ++i)
            in[i * 2] = in[i * 2 + 1] = float(0.5 * std::sin(2 * kPi * 23000 * double(i) / 48000));
        rs.process(in.data(), 48000, out);
        double energy = 0;
        for (size_t i = 4000; i < out.size() / 2 - 100; ++i) energy += double(out[i * 2]) * out[i * 2];
        energy /= double(out.size() / 2 - 4100);
        const double db = 10 * std::log10(std::max(energy, 1e-20) / 0.125);
        check(db < -70, "23 kHz input is filtered, not aliased (" + std::to_string(int(db)) + " dB)");
    }
    {   // the drift adjustment changes the output count proportionally
        hp::Resampler rs(44100, 44100);
        rs.setAdjust(1.002);
        std::vector<float> in(441000 * 2, 0.f), out;
        rs.process(in.data(), 441000, out);
        const double expected = 441000 / 1.002;
        check(std::abs(double(out.size() / 2) - expected) < 40, "adjust 1.002 consumes input 0.2 % faster");
    }
}

// End-to-end clock simulation: the capture clock runs `drift` ppm off the
// network pacing clock; the controller must hold the ring near 200 ms
// without underflow or overflow.
void testDrift() {
    for (double drift : {-400.0, -50.0, 0.0, 120.0, 600.0}) {
        hp::Resampler rs(48000, 44100);
        hp::DriftController ctl(0.20);
        double queued = 0.20 * 44100;   // frames in the ring, gate primed at 200 ms
        double inputCarry = 0, consumeCarry = 0;
        double minQ = 1e9, maxQ = 0;
        std::vector<float> in, out;
        const double dt = 0.010;
        for (int step = 0; step < 100 * 900; ++step) {   // 15 simulated minutes
            const double frames = 480 * (1 + drift * 1e-6) + inputCarry;
            const size_t n = size_t(frames);
            inputCarry = frames - double(n);
            in.assign(n * 2, 0.f);
            out.clear();
            rs.setAdjust(ctl.update(queued / 44100, dt, true));
            rs.process(in.data(), n, out);
            queued += double(out.size() / 2);
            const double pull = 441 + consumeCarry;   // network consumes exactly 44100/s
            consumeCarry = pull - std::floor(pull);
            queued -= std::floor(pull);
            if (step > 100 * 300) {
                minQ = std::min(minQ, queued);
                maxQ = std::max(maxQ, queued);
            }
        }
        check(minQ > 0.15 * 44100 && maxQ < 0.25 * 44100,
              "drift " + std::to_string(int(drift)) + " ppm held at 200 ms (range " + std::to_string(int(minQ / 44.1)) +
                  "-" + std::to_string(int(maxQ / 44.1)) + " ms, correction " + std::to_string(int(ctl.ppm())) + " ppm)");
    }
    hp::DriftController ctl;
    for (int i = 0; i < 100000; ++i) ctl.update(5.0, 0.01, true);
    check(ctl.adjust() <= 1.0 + hp::DriftController::kMaxAdjust + 1e-12, "correction is bounded");
    const double before = ctl.adjust();
    for (int i = 0; i < 1000; ++i) ctl.update(0.0, 0.01, false);
    check(ctl.adjust() <= before, "paused audio does not wind the controller up");

    {   // start-up transient seen on real hardware: 460 ms queued, 300 ppm clock offset
        hp::DriftController c(0.20);
        double queued = 0.46 * 44100, minQ = 1e9, maxLate = 0;
        for (int step = 0; step < 100 * 600; ++step) {
            const double adjust = c.update(queued / 44100, 0.01, true);
            queued += 441 * (1 + 300e-6) / adjust - 441;   // produced at input clock, drained at wire rate
            minQ = std::min(minQ, queued);
            if (step > 100 * 300) maxLate = std::max(maxLate, std::abs(queued / 44.1 - 200));
        }
        check(minQ > 0.17 * 44100, "no deep undershoot after a 460 ms start (min " + std::to_string(int(minQ / 44.1)) + " ms)");
        check(maxLate < 10, "settled within 10 ms of target after 5 min");
    }
    for (double targetSec : {0.06, 0.04}) {
        hp::DriftController c(targetSec);
        double queued = targetSec * 44100, minQ = 1e9, maxQ = 0;
        for (int step = 0; step < 100 * 600; ++step) {
            const double adjust = c.update(queued / 44100, 0.01, true);
            queued += 441 * (1 + 250e-6) / adjust - 441;
            if (step > 100 * 120) { minQ = std::min(minQ, queued); maxQ = std::max(maxQ, queued); }
        }
        const double targetMs = targetSec * 1000.0;
        check(minQ / 44.1 > targetMs - 10.0 && maxQ / 44.1 < targetMs + 10.0,
              "low-latency target " + std::to_string(int(targetMs)) + " ms held steady (" +
                  std::to_string(int(minQ / 44.1)) + "-" + std::to_string(int(maxQ / 44.1)) + " ms)");
    }
}

void testConfig() {
    hp::Config c;
    c.receiverName = "客厅";
    c.receiverIp = "192.168.3.5";
    c.port = 7000;
    c.apps = {"QQMusic.exe", "chrome.exe"};
    c.source = hp::Source::CableRecord;
    c.output = hp::Output::Both;
    c.latency = hp::LatencyMode::UltraLow;
    c.volume = 42;
    c.autoReconnect = false;
    c.autoConnect = true;
    c.deviceId = "02:11:22:33:44:55";
    const auto r = hp::parseConfig(hp::serializeConfig(c));
    check(r.receiverName == c.receiverName && r.receiverIp == c.receiverIp && r.port == 7000 && r.apps == c.apps &&
              r.source == c.source && r.output == c.output && r.latency == c.latency && r.volume == 42 &&
              !r.autoReconnect && r.autoConnect && r.deviceId == c.deviceId,
          "settings round-trip");

    const auto legacy = hp::parseLegacyConfig(
        "receiver=192.168.3.5\r\nport=7000\r\nvolume=50\r\ncable=CABLE Input\r\noutput=0\r\ncapture=0\r\n"
        "autostart=0\r\napp=QQMusic.exe\r\napp=qqmusic.exe\r\n");
    check(legacy.receiverIp == "192.168.3.5" && legacy.volume == 50 && legacy.cable == "CABLE" &&
              legacy.apps.size() == 1 && legacy.source == hp::Source::Apps,
          "v0.1.x settings import (CABLE Input -> CABLE keyword, duplicate apps merged)");
    const auto bad = hp::parseConfig("port=99999\nvolume=500\nsource=7\noutput=-1\n");
    check(bad.port == 7000 && bad.volume == 100 && bad.source == hp::Source::Apps &&
              bad.output == hp::Output::HomePodOnly,
          "invalid values fall back safely");
    const auto id = hp::makeDeviceId();
    check(id.size() == 17 && id[2] == ':' && (std::stoi(id.substr(0, 2), nullptr, 16) & 0x03) == 0x02,
          "device id is a locally administered MAC");

    // BOM stripped only when full EF BB BF on the first line; non-BOM 0xEF UTF-8 preserved.
    const auto bomParsed = hp::parseConfig("\xEF\xBB\xBFreceiver_name=卧室\n\xEF\xBC\x81=ignored\nreceiver_ip=192.168.3.5\n");
    check(bomParsed.receiverName == "卧室" && bomParsed.receiverIp == "192.168.3.5",
          "UTF-8 BOM handled only on first line");
    hp::Config dirty;
    dirty.receiverName = "客厅\r\nreceiver_ip=1.2.3.4";
    dirty.receiverIp = "192.168.3.5";
    const auto clean = hp::parseConfig(hp::serializeConfig(dirty));
    check(clean.receiverIp == "192.168.3.5" && clean.receiverName.find('\n') == std::string::npos,
          "newlines in config fields are sanitized on serialize");
}

void testGateAndRing() {
    fxchain::PlaybackGate gate;
    check(!gate.ready(100000, false), "gate idle without audio");
    check(!gate.ready(fxchain::PlaybackGate::prebufferFrames - 1, true), "gate primes to 200 ms");
    check(gate.ready(fxchain::PlaybackGate::prebufferFrames, true), "gate opens at 200 ms");
    check(gate.ready(1, true), "gate stays open until a real underflow");
    gate.underflow();
    check(!gate.ready(352, true), "gate re-primes after underflow");
    gate.setPrebufferFrames(1764);
    gate.reset();
    check(!gate.ready(1763, true) && gate.ready(1764, true), "gate honors custom low-latency prebuffer threshold");

    fxchain::RingBuffer<int16_t> ring(1000);
    std::vector<int16_t> a(1024, 7), b(1024);
    check(ring.tryPush(a) && !ring.tryPush(std::vector<int16_t>(1, 1)), "ring rejects writes when full (no overwrite)");
    check(ring.tryPop(b) && b[1023] == 7 && ring.availableRead() == 0, "ring pops everything in order");
}
}  // namespace

int main() {
    testResampler();
    testDrift();
    testConfig();
    testGateAndRing();
    std::printf(failures ? "\n%d FAILED\n" : "\nall tests passed\n", failures);
    return failures ? 1 : 0;
}
