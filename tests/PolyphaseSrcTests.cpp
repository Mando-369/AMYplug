// SPDX-License-Identifier: AGPL-3.0-or-later OR MIT
//
// The 44.1k -> host sample-rate converter. The property that matters is NOT "does it
// resample" but "does it resample the SAME WAY wherever a note happens to start" — that is
// exactly what juce::LagrangeInterpolator did not do, and why every DX7 note came out with a
// different timbre at a 48 kHz host (42 dB of harmonic wander, measured).
#include <catch2/catch_test_macros.hpp>
#include <catch2/catch_approx.hpp>
#include "dsp/PolyphaseSrc.h"
#include <algorithm>
#include <cmath>
#include <vector>

using Catch::Approx;
using namespace amyplug;

namespace
{
// Magnitude at one frequency, Hann-windowed so the bins do not smear.
double magAt(const std::vector<float>& x, double freq, double sr)
{
    const int n = (int) x.size();
    double re = 0.0, im = 0.0;
    for (int i = 0; i < n; ++i)
    {
        const double w = 0.5 - 0.5 * std::cos(6.283185307179586 * i / (n - 1));
        const double a = 6.283185307179586 * freq * i / sr;
        re += x[(size_t) i] * w * std::cos(a);
        im -= x[(size_t) i] * w * std::sin(a);
    }
    return std::sqrt(re * re + im * im) / n;
}

std::vector<float> sine(double freq, double sr, int n, double startPhase = 0.0)
{
    std::vector<float> v((size_t) n);
    for (int i = 0; i < n; ++i)
        v[(size_t) i] = (float) std::sin(6.283185307179586 * freq * i / sr + startPhase);
    return v;
}
} // namespace

TEST_CASE("SRC reduces the common rates to small exact ratios")
{
    PolyphaseSrc s;
    REQUIRE(s.prepare(44100.0, 48000.0));    // 160/147
    REQUIRE_FALSE(s.isBypass());
    REQUIRE(s.prepare(44100.0, 96000.0));    // 320/147
    REQUIRE(s.prepare(44100.0, 88200.0));    // 2/1
    REQUIRE(s.prepare(44100.0, 44100.0));
    REQUIRE(s.isBypass());                   // unity: no filtering at all
    // A clock that will not reduce would need thousands of phases — refuse, don't allocate.
    REQUIRE_FALSE(s.prepare(44100.0, 44099.0));
}

TEST_CASE("SRC at unity is a bit-exact passthrough")
{
    PolyphaseSrc s; REQUIRE(s.prepare(48000.0, 48000.0));
    const auto in = sine(1000.0, 48000.0, 512);
    std::vector<float> out(512);
    REQUIRE(s.process(in.data(), out.data(), 512) == 512);
    for (int i = 0; i < 512; ++i) REQUIRE(out[(size_t) i] == in[(size_t) i]);
}

TEST_CASE("SRC preserves frequency and level, and keeps distortion low")
{
    PolyphaseSrc s; REQUIRE(s.prepare(44100.0, 48000.0));
    const int nOut = 16384;
    const int nIn  = s.inputNeededFor(nOut) + PolyphaseSrc::kTaps;
    const auto in = sine(1000.0, 44100.0, nIn);
    std::vector<float> out((size_t) nOut);
    s.process(in.data(), out.data(), nOut);

    // Skip the filter's start-up so the window sees steady state.
    std::vector<float> tail(out.begin() + 4096, out.end());
    const double fund = magAt(tail, 1000.0, 48000.0);
    CHECK(fund > 0.2);                                   // level preserved (Hann halves it)
    for (double h : { 2000.0, 3000.0, 5000.0 })
    { INFO(h << " Hz"); CHECK(magAt(tail, h, 48000.0) < fund * 0.002); }   // < -54 dB
    // The image of a 1 kHz tone would land at 44100-1000 = 43100 Hz, folded to 4900 Hz.
    CHECK(magAt(tail, 4900.0, 48000.0) < fund * 0.002);
}

TEST_CASE("SRC response does not depend on where the signal starts")
{
    // THE regression. Lagrange's response varies with the fractional phase it lands on, so
    // the same note started at different offsets came out with a different spectrum. Here
    // the same tone is fed starting at eight different sample offsets; every run must give
    // the same magnitude to a fraction of a dB.
    double lo = 1.0e30, hi = -1.0e30;
    for (int offset = 0; offset < 8; ++offset)
    {
        PolyphaseSrc s; REQUIRE(s.prepare(44100.0, 48000.0));
        const int nOut = 8192;
        const int nIn  = s.inputNeededFor(nOut) + PolyphaseSrc::kTaps + offset;
        std::vector<float> in((size_t) nIn, 0.0f);
        const auto tone = sine(3000.0, 44100.0, nIn - offset);
        for (size_t i = 0; i < tone.size(); ++i) in[(size_t) offset + i] = tone[i];

        std::vector<float> out((size_t) nOut);
        s.process(in.data(), out.data(), nOut);
        std::vector<float> tail(out.begin() + 2048, out.end());
        const double m = magAt(tail, 3000.0, 48000.0);
        lo = std::min(lo, m); hi = std::max(hi, m);
    }
    const double spreadDb = 20.0 * std::log10(hi / lo);
    INFO("spread across start offsets: " << spreadDb << " dB");
    CHECK(spreadDb < 0.1);        // Lagrange varies by tens of dB on the same test
}

TEST_CASE("SRC consumes exactly what it says it will")
{
    PolyphaseSrc s; REQUIRE(s.prepare(44100.0, 48000.0));
    const auto in = sine(500.0, 44100.0, 8192);
    std::vector<float> out(512);
    for (int block = 0; block < 12; ++block)
    {
        const int predicted = s.inputNeededFor(512);
        const int used = s.process(in.data(), out.data(), 512);
        INFO("block " << block);
        REQUIRE(used == predicted);        // or the caller's buffer accounting drifts
    }
}
