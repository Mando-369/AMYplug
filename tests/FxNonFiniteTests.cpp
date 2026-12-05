// SPDX-License-Identifier: AGPL-3.0-or-later OR MIT
//
// AMYplugFX must survive a non-finite sample. Tom, 2026-12-05: ADR F760X in Logic went
// quiet after one NaN at its input and did not come back -- a single non-finite sample
// stays in every recursive state (filter, follower, EQ, chorus / echo / reverb lines,
// the diode's DC blocker) until the plug-in is reloaded. Here it is worse than silence:
// the diode's output clamp turns a NaN into +ceiling, so a poisoned chain plays a held
// full-scale DC that no output check alone would ever see.
//
// Every render is compared against a clean render of the same programme through a fresh
// processor, with every effect switched on so every state carries signal. The clean
// programme is 0 where the input faults go, so a correct input guard is bit-identical
// to it, not merely close.
#include <catch2/catch_test_macros.hpp>

#include "fx/FxProcessor.h"
#include <juce_gui_basics/juce_gui_basics.h>
#include <cmath>
#include <cstdio>
#include <limits>
#include <memory>
#include <random>
#include <vector>

using namespace amyplug;

namespace
{
constexpr double kSr    = 48000.0;
constexpr int    kBlock = 512;
constexpr int    kTotal = (int) (kSr * 10.0) / kBlock * kBlock;   // 10 s
constexpr int    kBadAt = (int) kSr + 100;                        // input fault, 1 s in
constexpr int    kPoisonAt = (int) kSr / kBlock * kBlock;         // a block start, ~1 s in
constexpr int    kTailFrom = kTotal - (int) (2.0 * kSr);          // the last 2 s

void set(FxProcessor& p, const char* id, float v)
{
    auto* param = p.apvts().getParameter(id);
    REQUIRE(param != nullptr);
    param->setValueNotifyingHost(param->convertTo0to1(v));
}

std::unique_ptr<FxProcessor> makeProc(double sr = kSr)
{
    auto p = std::make_unique<FxProcessor>();
    p->setPlayConfigDetails(2, 2, sr, kBlock);
    p->prepareToPlay(sr, kBlock);
    // Everything on, so every recursive state carries signal. Bits only on the
    // crusher: its decimation counter restarts on a reset, which shifts the hold
    // phase for good -- correct behaviour, but it would hide the comparison.
    set(*p, fxid::fltType, 0.0f);      set(*p, fxid::cutoff, 3000.0f);
    set(*p, fxid::reso, 2.0f);         set(*p, fxid::envAmt, 1.5f);
    set(*p, fxid::eqLow, 4.0f);        set(*p, fxid::eqMid, -3.0f);   set(*p, fxid::eqHigh, 2.0f);
    set(*p, fxid::choMix, 0.4f);
    set(*p, fxid::echMix, 0.4f);       set(*p, fxid::echTime, 250.0f);
    set(*p, fxid::echFb, 0.35f);       set(*p, fxid::echTone, 0.3f);
    set(*p, fxid::revMix, 0.3f);
    set(*p, fxid::bits, 12.0f);
    set(*p, fxid::drive, 3.0f);
    set(*p, fxid::mix, 0.8f);          // the dry path is in use too
    return p;
}

struct Render { std::vector<float> l, r; bool finite = true; };

Render render(FxProcessor& p, const std::vector<float>& progL, const std::vector<float>& progR,
              bool inputFault, bool poison)
{
    Render out;
    out.l.resize((size_t) kTotal); out.r.resize((size_t) kTotal);
    juce::AudioBuffer<float> b(2, kBlock);
    juce::MidiBuffer m;
    for (int pos = 0; pos < kTotal; pos += kBlock)
    {
        b.copyFrom(0, 0, progL.data() + pos, kBlock);
        b.copyFrom(1, 0, progR.data() + pos, kBlock);
        if (inputFault && kBadAt >= pos && kBadAt < pos + kBlock)
        {
            b.setSample(0, kBadAt - pos, std::numeric_limits<float>::quiet_NaN());
            b.setSample(1, kBadAt - pos, std::numeric_limits<float>::infinity());
        }
        if (poison && pos == kPoisonAt) p.testPoison.store(true);

        p.processBlock(b, m);

        for (int i = 0; i < kBlock; ++i)
        {
            const float l = b.getSample(0, i), r = b.getSample(1, i);
            if (! std::isfinite(l) || ! std::isfinite(r)) out.finite = false;
            out.l[(size_t) (pos + i)] = l;
            out.r[(size_t) (pos + i)] = r;
        }
    }
    return out;
}

// Worst |difference| and RMS difference from `from` on, in dB re the clean RMS there.
void compare(const Render& a, const Render& clean, int from, double& peakDb, double& rmsDb)
{
    double e2 = 0.0, s2 = 0.0, pk = 0.0;
    for (int i = from; i < kTotal; ++i)
        for (int ch = 0; ch < 2; ++ch)
        {
            const double c = ch == 0 ? clean.l[(size_t) i] : clean.r[(size_t) i];
            const double d = (ch == 0 ? a.l[(size_t) i] : a.r[(size_t) i]) - c;
            e2 += d * d; s2 += c * c; pk = std::max(pk, std::abs(d));
        }
    const double count = 2.0 * (kTotal - from);
    const double ref   = std::sqrt(s2 / count);
    rmsDb  = 20.0 * std::log10(std::max(std::sqrt(e2 / count), 1e-30) / ref);
    peakDb = 20.0 * std::log10(std::max(pk, 1e-30) / ref);
}
} // namespace

TEST_CASE("nonfinite: one NaN / Inf costs a dropout at most, then nothing", "[nonfinite]")
{
    juce::ScopedJuceInitialiser_GUI juceInit;

    // Programme: decorrelated noise plus a 440 Hz tone, around -12 dBFS.
    std::vector<float> progL((size_t) kTotal), progR((size_t) kTotal);
    {
        std::mt19937 rng(5);
        std::normal_distribution<double> nd(0.0, 0.08);
        for (int i = 0; i < kTotal; ++i)
        {
            const double tone = 0.15 * std::sin(2.0 * 3.14159265358979 * 440.0 * i / kSr);
            progL[(size_t) i] = (float) (tone + nd(rng));
            progR[(size_t) i] = (float) (tone + nd(rng));
        }
        progL[(size_t) kBadAt] = progR[(size_t) kBadAt] = 0.0f;
    }

    auto pClean = makeProc();
    const auto clean = render(*pClean, progL, progR, false, false);
    REQUIRE(clean.finite);
    REQUIRE(pClean->nonFiniteInputs() == 0);
    REQUIRE(pClean->nonFiniteResets() == 0);

    SECTION("a NaN on the left and an Inf on the right at the input")
    {
        auto p = makeProc();
        const auto r = render(*p, progL, progR, true, false);
        double pkDb = 0.0, rmsDb = 0.0;
        compare(r, clean, 0, pkDb, rmsDb);
        std::printf("  nonfinite input: in %u, resets %u, worst diff %.1f dB re RMS (whole render)\n",
                    p->nonFiniteInputs(), p->nonFiniteResets(), pkDb);
        CHECK(r.finite);
        CHECK(p->nonFiniteInputs() == 2);
        CHECK(p->nonFiniteResets() == 0);
        CHECK(pkDb < -120.0);
    }

    SECTION("one NaN planted in the chain's states")
    {
        auto p = makeProc();
        const auto r = render(*p, progL, progR, false, true);
        double pkDb = 0.0, rmsDb = 0.0;
        compare(r, clean, kTailFrom, pkDb, rmsDb);
        std::printf("  nonfinite poison: resets %u, last 2 s RMS diff %.1f dB, worst %.1f dB re RMS\n",
                    p->nonFiniteResets(), rmsDb, pkDb);
        CHECK(r.finite);
        CHECK(p->nonFiniteResets() == 1);
        CHECK(p->nonFiniteInputs() == 0);
        CHECK(rmsDb < -80.0);
    }

    SECTION("the reset fits in a block at 192 kHz")
    {
        // The echo lines are 1 s each and the reverb's scale with the rate, so this is
        // the worst case: about 3 MB to clear.
        auto p = makeProc(192000.0);
        double worst = 0.0;
        for (int k = 0; k < 20; ++k)
        {
            const auto t0 = juce::Time::getHighResolutionTicks();
            p->resetChainState();
            const auto t1 = juce::Time::getHighResolutionTicks();
            worst = std::max(worst, juce::Time::highResolutionTicksToSeconds(t1 - t0));
        }
        const double budget = kBlock / 192000.0;
        std::printf("  nonfinite reset at 192 kHz: %.1f us worst of 20 (block %.0f us)\n",
                    worst * 1e6, budget * 1e6);
        CHECK(worst < 0.25 * budget);
    }
}
