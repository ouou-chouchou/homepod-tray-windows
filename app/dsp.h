// SPDX-License-Identifier: Apache-2.0
// Stereo float resampler with a continuously adjustable ratio.
//
// Converts the capture rate (usually 48000) to the AirPlay wire rate 44100
// and, at the same time, absorbs the small clock difference between the PC
// audio clock and the network pacing clock (a few hundred ppm at most).
// Polyphase Kaiser-windowed sinc (64 taps, ~80 dB stop band), 256 phases
// with linear interpolation between neighbouring phases.
#pragma once
#include <algorithm>
#include <cmath>
#include <cstddef>
#include <vector>

namespace hp {

class Resampler {
public:
    static constexpr int kHalf = 32;                 // taps per side
    static constexpr int kTaps = 2 * kHalf;
    static constexpr int kPhases = 256;

    Resampler(double inRate, double outRate) : nominal_(inRate / outRate) {
        const double pi = 3.14159265358979323846;
        // Low-pass at 0.91 x the lower Nyquist, in input-sample units.
        const double cutoff = 0.91 * std::min(1.0, outRate / inRate);
        const double beta = 8.0;   // Kaiser window, ~80 dB side lobes
        const auto bessel0 = [](double x) {
            double sum = 1, term = 1;
            for (int k = 1; k < 40; ++k) { term *= (x / (2 * k)) * (x / (2 * k)); sum += term; }
            return sum;
        };
        const double norm = bessel0(beta);
        table_.assign(size_t(kPhases + 1) * kTaps, 0.f);
        for (int p = 0; p <= kPhases; ++p) {
            const double frac = double(p) / kPhases;
            double sum = 0;
            float* row = &table_[size_t(p) * kTaps];
            for (int j = 0; j < kTaps; ++j) {
                const double t = double(j - kHalf + 1) - frac;   // distance from output instant
                const double x = cutoff * t;
                const double sinc = std::abs(x) < 1e-12 ? 1.0 : std::sin(pi * x) / (pi * x);
                const double u = t / double(kHalf);              // -1..1
                const double w = std::abs(u) >= 1.0 ? 0.0 : bessel0(beta * std::sqrt(1 - u * u)) / norm;
                row[j] = float(cutoff * sinc * w);
                sum += cutoff * sinc * w;
            }
            for (int j = 0; j < kTaps; ++j) row[j] = float(row[j] / sum);   // unity DC gain
        }
        reset();
    }

    void reset() {
        history_.assign(size_t(kHalf - 1) * 2, 0.f);   // silent left context
        pos_ = double(kHalf - 1);
    }

    // `adjust` multiplies the input step: > 1 consumes input faster (fewer
    // output frames), < 1 slower. Keep within a few thousand ppm.
    void setAdjust(double adjust) { adjust_ = adjust; }
    double adjust() const { return adjust_; }

    // Appends resampled interleaved stereo frames to `out`.
    void process(const float* in, size_t frames, std::vector<float>& out) {
        history_.insert(history_.end(), in, in + frames * 2);
        const size_t available = history_.size() / 2;
        const double step = nominal_ * adjust_;
        float coef[kTaps];
        while (true) {
            const size_t i = size_t(pos_);
            if (i + kHalf >= available) break;          // need x[i+kHalf]
            const double phase = (pos_ - double(i)) * kPhases;
            const int p = std::min(int(phase), kPhases - 1);
            const float f = float(phase - p);
            const float* a = &table_[size_t(p) * kTaps];
            const float* b = a + kTaps;
            for (int j = 0; j < kTaps; ++j) coef[j] = a[j] + f * (b[j] - a[j]);
            const float* x = &history_[(i + 1 - kHalf) * 2];
            float l = 0, r = 0;
            for (int j = 0; j < kTaps; ++j) {
                l += x[j * 2] * coef[j];
                r += x[j * 2 + 1] * coef[j];
            }
            out.push_back(l);
            out.push_back(r);
            pos_ += step;
        }
        // Drop input that no future output can reach.
        const size_t keepFrom = size_t(pos_) + 1 - kHalf;
        if (keepFrom > 0 && keepFrom <= available) {
            history_.erase(history_.begin(), history_.begin() + std::ptrdiff_t(keepFrom * 2));
            pos_ -= double(keepFrom);
        }
    }

private:
    double nominal_;
    double adjust_ = 1.0;
    double pos_ = 0;
    std::vector<float> table_;
    std::vector<float> history_;
};

// Proportional-integral controller that keeps the network ring at a target
// fill level by nudging the resampler ratio. Frozen while no audio flows so
// pauses never wind it up.
class DriftController {
public:
    static constexpr double kMaxAdjust = 0.002;   // +-2000 ppm (about 3.5 cents)
    explicit DriftController(double targetSeconds = 0.20) : target_(targetSeconds) {}

    // `level` = seconds currently queued, `dt` = seconds since last update.
    double update(double level, double dt, bool flowing) {
        dt = std::clamp(dt, 0.0, 0.5);
        if (!flowing) { smoothed_ = -1; return adjust(); }
        if (smoothed_ < 0) smoothed_ = level;
        const double alpha = 1.0 - std::exp(-dt / 1.5);   // ~1.5 s smoothing of the jittery level
        smoothed_ += alpha * (level - smoothed_);
        const double error = smoothed_ - target_;
        proportional_ = kP * error;
        // Anti-windup: stop integrating while the output is saturated in the
        // direction of the error, otherwise a long start-up transient fills
        // the integrator and the level overshoots far past the target.
        const double raw = proportional_ + integral_;
        const bool saturated = (raw >= kMaxAdjust && error > 0) || (raw <= -kMaxAdjust && error < 0);
        if (!saturated) integral_ = std::clamp(integral_ + kI * error * dt, -kMaxIntegral, kMaxIntegral);
        return adjust();
    }
    // > 1 when too much audio is queued (consume input faster).
    double adjust() const { return 1.0 + std::clamp(proportional_ + integral_, -kMaxAdjust, kMaxAdjust); }
    double ppm() const { return (adjust() - 1.0) * 1e6; }
    double smoothedLevel() const { return smoothed_; }
    void resetLevel() { smoothed_ = -1; proportional_ = 0; }

private:
    static constexpr double kP = 0.02;     // 100 ms error -> 2000 ppm
    static constexpr double kI = 0.0001;   // critically damped with kP (tau ~ 100 s)
    static constexpr double kMaxIntegral = 0.001;   // real clock offsets are far below 1000 ppm
    double target_;
    double smoothed_ = -1;
    double integral_ = 0;
    double proportional_ = 0;
};

}  // namespace hp
