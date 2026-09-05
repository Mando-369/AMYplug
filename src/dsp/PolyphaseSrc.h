// SPDX-License-Identifier: AGPL-3.0-or-later OR MIT
#pragma once
//
// PolyphaseSrc — rational sample-rate conversion, L up / M down, windowed-sinc polyphase.
//
// ⚠️ Why this replaced juce::LagrangeInterpolator.
//
// AMY renders at a fixed 44100 (AMY_SAMPLE_RATE), so at any other host rate every sample is
// converted. Lagrange is an ARBITRARY-RATIO interpolator whose frequency response depends on
// the fractional phase it happens to land on — near phase 0 it passes through, near 0.5 it
// smooths hard. Its subsample position advances continuously, so every note-on met a
// different response and the timbre wandered note to note. Measured on nine overlapping
// notes, worst wander of any harmonic's level:
//
//     DX7 SYN-LEAD 2   @44100 (bypassed): 10.0 dB      @48000 (Lagrange): 42.2 dB
//     DX7 CLAV 1       @44100 (bypassed):  4.1 dB      @48000 (Lagrange):  8.6 dB
//
// Heard as phasing inside every note and the pluck disappearing once the voices cycled.
//
// A rational polyphase design fixes both halves of that:
//   * the ratio is EXACT (48000/44100 = 160/147), so the phase sequence repeats and nothing
//     drifts — no accumulating latency, no note-dependent offset;
//   * every one of the L phases is a slice of ONE long windowed-sinc prototype, so all of
//     them share the same magnitude response and linear phase. Which phase a note lands on
//     stops mattering, which is the actual cure.
//
// Cost is kTaps multiply-adds per output sample; the L-times-upsampled stream is never
// materialised. RT-safe: prepare() allocates, process() does not.

#include <algorithm>
#include <cmath>
#include <numeric>
#include <vector>

namespace amyplug
{
class PolyphaseSrc
{
    static constexpr double kPi    = 3.14159265358979323846;
    static constexpr double kTwoPi = 2.0 * kPi;

public:
    // Taps per phase. The prototype is kTaps * L long, so the transition band is roughly
    // inputRate / kTaps wide — 48 gives about 900 Hz at 44.1k, tight enough to keep the top
    // octave while killing the images.
    static constexpr int kTaps = 48;

    // Returns false if the ratio needs an impractically large filter bank, in which case the
    // caller should fall back. Allocates; call from prepareToPlay, never the audio thread.
    bool prepare(double inRate, double outRate)
    {
        L = M = 1;
        coeffs.clear();
        hist.assign(kTaps, 0.0f);
        histPos = 0;
        phase = 0;

        if (inRate <= 0.0 || outRate <= 0.0) return false;
        const long in  = (long) std::llround(inRate);
        const long out = (long) std::llround(outRate);
        const long g   = std::gcd(in, out);
        if (g <= 0) return false;
        const long l = out / g, m = in / g;
        // 44.1k -> 48k reduces to 160/147; 96k to 320/147; 88.2k to 2/1. A host rate that
        // does not reduce (a nonstandard clock) would want a bank of thousands of phases —
        // refuse rather than allocate megabytes.
        if (l > 1024 || m > 1024) return false;
        L = (int) l; M = (int) m;
        if (L == M) return true;                    // unity: process() short-circuits

        // Prototype lowpass at the lower of the two Nyquists, expressed against the
        // L-times-upsampled rate, with gain L to make up the interpolation loss.
        const int    n  = kTaps * L;
        const double fc = 0.5 / (double) std::max(L, M) * 0.95;   // cycles/sample, margin for the transition
        const double beta = 9.0;                                    // Kaiser: about -90 dB stopband
        coeffs.resize((size_t) n);
        const double mid = (double) (n - 1) * 0.5;
        const double i0b = besselI0(beta);
        for (int i = 0; i < n; ++i)
        {
            const double t = (double) i - mid;
            const double sinc = (std::abs(t) < 1.0e-9) ? 2.0 * fc
                                                       : std::sin(kTwoPi * fc * t)
                                                         / (kPi * t);
            const double r = 2.0 * (double) i / (double) (n - 1) - 1.0;
            const double w = besselI0(beta * std::sqrt(std::max(0.0, 1.0 - r * r))) / i0b;
            coeffs[(size_t) i] = (float) (sinc * w * (double) L);
        }
        return true;
    }

    void reset()
    {
        std::fill(hist.begin(), hist.end(), 0.0f);
        histPos = 0;
        phase   = 0;
    }

    bool isBypass() const noexcept { return L == M; }

    // Input samples this many outputs will consume, given the current phase. Deterministic —
    // the caller uses it to guarantee availability, so process() never runs dry.
    int inputNeededFor(int numOut) const noexcept
    {
        if (L == M) return numOut;
        return (int) (((long long) phase + (long long) numOut * M) / L);
    }

    // Produce exactly numOut samples; returns the input samples consumed. `src` must hold at
    // least inputNeededFor(numOut).
    int process(const float* src, float* dst, int numOut) noexcept
    {
        if (L == M)
        {
            for (int i = 0; i < numOut; ++i) dst[i] = src[i];
            return numOut;
        }
        int used = 0;
        for (int i = 0; i < numOut; ++i)
        {
            // hist[histPos] is the OLDEST sample; walk forward so tap k lines up with the
            // prototype slice for this phase.
            const float* h = coeffs.data() + phase;
            double acc = 0.0;
            int p = histPos;
            for (int k = 0; k < kTaps; ++k)
            {
                acc += (double) h[(kTaps - 1 - k) * L] * (double) hist[(size_t) p];
                if (++p == kTaps) p = 0;
            }
            dst[i] = (float) acc;

            phase += M;
            while (phase >= L)
            {
                phase -= L;
                hist[(size_t) histPos] = src[used++];
                if (++histPos == kTaps) histPos = 0;
            }
        }
        return used;
    }

private:
    static double besselI0(double x)
    {
        double sum = 1.0, term = 1.0;
        for (int k = 1; k < 40; ++k)
        {
            term *= (x * 0.5) / (double) k;
            sum  += term * term;
            if (term * term < 1.0e-18 * sum) break;
        }
        return sum;
    }

    int L = 1, M = 1, phase = 0, histPos = 0;
    std::vector<float> coeffs;   // kTaps * L, phase-major slices strided by L
    std::vector<float> hist;     // kTaps input samples, ring
};
} // namespace amyplug
