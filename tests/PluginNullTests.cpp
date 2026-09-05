// SPDX-License-Identifier: AGPL-3.0-or-later OR MIT
//
// THE acceptance criterion, applied to the WHOLE PLUGIN with the user's own MIDI:
//
//     A working DX7 produces 100% identical notes at identical velocity.
//
// testmidi/AMY-midi-TEST-ATTACK-PHASING.mid is 48, 46, 48, 46, 48, 51 — every note at
// velocity 100, none overlapping. Note 48 occurs THREE times and note 46 TWICE at the
// same velocity, so each repeat must render identically to its first occurrence.
//
// This runs the real AmyPlugProcessor: NoteRouter, PatchModel, libamy, the resampler,
// EQ, clipper and FX. Compare its residual against the bare-libamy figure (-53.6 dB,
// tests/VoiceReuseNullTests.cpp) to see whether our chain adds a second fault on top.
//
// ⚠️ Note-ons land on AMY's 256-sample internal grid, so two occurrences of the same
// note can start up to 256 samples apart even when the audio is otherwise identical.
// A raw sample-by-sample null would report that timing quantisation as a huge
// difference. So the null is reported BEST-ALIGNED (the shift in +/-384 samples that
// minimises the residual) and the required shift is printed separately — the shift is
// timing jitter, the residual is genuine waveform difference. Conflating the two is
// how earlier measurements in this investigation produced false findings.
#include <catch2/catch_test_macros.hpp>
#include <juce_audio_processors/juce_audio_processors.h>
#include <algorithm>
#include <cmath>
#include <cstdio>
#include <vector>
#include "AmyPlugProcessor.h"
#include "state/Parameters.h"
extern "C" {
#include "amy.h"
}

namespace
{
using Proc = amyplug::AmyPlugProcessor;

void pump(int ms = 250)
{
    if (auto* mm = juce::MessageManager::getInstanceWithoutCreating())
        mm->runDispatchLoopUntil(ms);
}

std::unique_ptr<Proc> makeProcessor(double sampleRate, int blockSize)
{
    auto p = std::make_unique<Proc>();
    p->setPlayConfigDetails(0, 2, sampleRate, blockSize);
    p->prepareToPlay(sampleRate, blockSize);
    pump();
    for (int i = 0; i < 2; ++i)   // the first block after claiming the engine is silent by design
    {
        juce::AudioBuffer<float> warm(2, blockSize); warm.clear();
        juce::MidiBuffer none;
        p->processBlock(warm, none);
    }
    pump();
    return p;
}

struct Ev { int sample; bool on; int note; };

// The user's loop, in MIDI ticks (division 96, no tempo event -> 120 BPM, 0.5 s/quarter).
const int kTicks[6][2] = { {0,24}, {72,96}, {144,168}, {216,240}, {288,312}, {336,360} };
const int kNotes[6]    = { 48, 46, 48, 46, 48, 51 };
constexpr int kLoops   = 3;      // the user's render is three passes of the loop
constexpr int kLoopLen = 384;    // ticks per pass

std::vector<Ev> loopEvents(double sr)
{
    const double samplesPerTick = (0.5 / 96.0) * sr;
    std::vector<Ev> ev;
    for (int L = 0; L < kLoops; ++L)
        for (int i = 0; i < 6; ++i)
        {
            const double base = L * kLoopLen;
            ev.push_back({ (int) std::llround((base + kTicks[i][0]) * samplesPerTick), true,  kNotes[i] });
            ev.push_back({ (int) std::llround((base + kTicks[i][1]) * samplesPerTick), false, kNotes[i] });
        }
    std::sort(ev.begin(), ev.end(), [] (const Ev& a, const Ev& b) { return a.sample < b.sample; });
    return ev;
}

// Render the whole loop, returning the left channel.
std::vector<float> renderLoop(Proc& p, double sr, int blockSize, int totalSamples)
{
    const auto ev = loopEvents(sr);
    std::vector<float> out;
    out.reserve((size_t) totalSamples);
    size_t next = 0;
    for (int pos = 0; pos < totalSamples; pos += blockSize)
    {
        const int n = std::min(blockSize, totalSamples - pos);
        juce::AudioBuffer<float> buf(2, n); buf.clear();
        juce::MidiBuffer midi;
        while (next < ev.size() && ev[next].sample < pos + n)
        {
            const int off = std::max(0, ev[next].sample - pos);
            midi.addEvent(ev[next].on ? juce::MidiMessage::noteOn (1, ev[next].note, (juce::uint8) 100)
                                      : juce::MidiMessage::noteOff(1, ev[next].note),
                          off);
            ++next;
        }
        p.processBlock(buf, midi);
        const float* l = buf.getReadPointer(0);
        for (int i = 0; i < n; ++i) out.push_back(l[i]);
    }
    return out;
}

double nullDbShift(const std::vector<float>& sig, size_t aStart, size_t bStart, size_t len, int shift)
{
    double d = 0.0, r = 0.0;
    for (size_t i = 0; i < len; ++i)
    {
        const size_t ai = aStart + i;
        const long long bi = (long long) bStart + (long long) i + shift;
        if (ai >= sig.size() || bi < 0 || (size_t) bi >= sig.size()) return 0.0;
        const double e = (double) sig[ai] - (double) sig[(size_t) bi];
        d += e * e; r += (double) sig[ai] * (double) sig[ai];
    }
    if (r <= 0.0) return 0.0;
    if (d <= 0.0) return -300.0;
    return 10.0 * std::log10(d / r);
}

// Find the real onsets in the rendered audio rather than trusting the MIDI tick times:
// the plugin has latency (resampler + block delay) and AMY quantises note-ons to its own
// 256-sample grid, so the audible onset is NOT at the scheduled sample. Assuming it is
// windows the wrong part of the note and reports garbage.
std::vector<size_t> detectOnsets(const std::vector<float>& sig, double sr)
{
    double peak = 0.0;
    for (float x : sig) peak = std::max(peak, (double) std::fabs(x));
    const double thresh = 0.02 * peak;
    const size_t quiet = (size_t) (0.030 * sr);   // 30 ms below threshold = a new note
    std::vector<size_t> on;
    size_t lastLoud = 0; bool armed = true;
    for (size_t i = 0; i < sig.size(); ++i)
    {
        if (std::fabs((double) sig[i]) >= thresh)
        {
            if (armed) { on.push_back(i); armed = false; }
            lastLoud = i;
        }
        else if (!armed && i - lastLoud > quiet) armed = true;
    }
    return on;
}

// Best alignment within +/-2500 samples; returns {dB, shift}.
std::pair<double,int> bestNull(const std::vector<float>& sig, size_t aStart, size_t bStart, size_t len)
{
    double best = 1e9; int bestShift = 0;
    for (int s = -2500; s <= 2500; ++s)
    {
        const double v = nullDbShift(sig, aStart, bStart, len, s);
        if (v < best) { best = v; bestShift = s; }
    }
    return { best, bestShift };
}

double attackMs(const std::vector<float>& sig, size_t start, size_t len, double sr)
{
    double peak = 0.0;
    for (size_t i = 0; i < len && start + i < sig.size(); ++i)
        peak = std::max(peak, (double) std::fabs(sig[start + i]));
    if (peak <= 0.0) return -1.0;
    for (size_t i = 0; i < len && start + i < sig.size(); ++i)
        if (std::fabs((double) sig[start + i]) >= 0.9 * peak)
            return 1000.0 * (double) i / sr;
    return -1.0;
}
} // namespace

TEST_CASE("the whole plugin, the user's MIDI: repeats of the same note must be identical",
          "[engine][.upstream][pluginnull]")
{
    juce::ScopedJuceInitialiser_GUI juceInit;

    for (double sr : { 44100.0, 48000.0 })
    {
        constexpr int blockSize = 512;
        auto p = makeProcessor(sr, blockSize);

        // DX7 SYN-LEAD 2, exactly as the user's render. Factory selection only —
        // "To Editor" is deliberately NOT used, because the user reports both degrade.
        if (auto* par = p->apvts().getParameter(amyplug::params::id::patchA))
            par->setValueNotifyingHost(par->convertTo0to1(224.0f));
        pump();
        for (int i = 0; i < 200; ++i)   // ~2.3 s of settle: the rebuild must be fully landed
        {
            juce::AudioBuffer<float> warm(2, blockSize); warm.clear();
            juce::MidiBuffer none;
            p->processBlock(warm, none);
        }
        pump();

        const double samplesPerTick = (0.5 / 96.0) * sr;
        const int total = (int) ((kLoops * kLoopLen + 60) * samplesPerTick);
        const auto sig = renderLoop(*p, sr, blockSize, total);

        // Window: onset to 60 ms later — the attack, which is what is in dispute.
        const size_t win = (size_t) (0.060 * sr);
        const auto detected = detectOnsets(sig, sr);

        std::printf("\n=== FULL PLUGIN, patch 224 (DX7 SYN-LEAD 2), %.0f Hz, user's MIDI ===\n", sr);
        std::printf("  detected %zu onsets (expected %d)\n", detected.size(), 6 * kLoops);
        if ((int) detected.size() != 6 * kLoops)
        { std::printf("  !! onset detection failed - not reporting\n"); continue; }
        for (size_t i = 0; i < detected.size(); ++i)
            std::printf("  note %2zu (midi %d)  attack %6.2f ms%s\n",
                        i + 1, kNotes[i % 6], attackMs(sig, detected[i], win, sr),
                        i == 6 ? "   <-- first REUSED voice" : "");
        const size_t* onset = detected.data();

        const int n48[3] = { 0, 2, 4 };
        const int n46[2] = { 1, 3 };
        (void) n46;
        std::printf("  -- repeats of note 48 (vel 100) vs its first occurrence --\n");
        for (int k = 1; k < 3; ++k)
        {
            auto r = bestNull(sig, onset[n48[0]], onset[n48[k]], win);
            std::printf("     occurrence %d:  %7.1f dB   (aligned by %+d samples)\n", k + 1, r.first, r.second);
        }
        std::printf("  -- repeats of note 46 (vel 100) vs its first occurrence --\n");
        {
            auto r = bestNull(sig, onset[n46[0]], onset[n46[1]], win);
            std::printf("     occurrence 2:  %7.1f dB   (aligned by %+d samples)\n", r.first, r.second);
        }
    }
}


// ---------------------------------------------------------------------------
// THE BISECT. Same engine, same notes, same voice count, same timing — the only
// difference is where the patch comes from:
//   A) AMY's own factory patch:  i1iv6K224Z
//   B) the wire AMYplug re-emits: PatchModel::toWireMessages() for the same patch
// PatchModel.cpp:296 sends emitFm() and NEVER K224 for the FM engine, so (B) is what
// the plugin actually plays. If (A) is punchy and (B) is not, the fault is our
// translation, and it is fully reproducible with no JUCE audio path involved.
// ---------------------------------------------------------------------------
namespace
{
double amyAttackMs(const std::vector<float>& v)
{
    double peak = 0.0;
    for (float x : v) peak = std::max(peak, (double) std::fabs(x));
    if (peak <= 0.0) return -1.0;
    for (size_t i = 0; i < v.size(); ++i)
        if (std::fabs((double) v[i]) >= 0.9 * peak)
            return 1000.0 * (double) i / (double) AMY_SAMPLE_RATE;
    return -1.0;
}

std::vector<float> amyCapture(int blocks)
{
    std::vector<float> out;
    for (int b = 0; b < blocks; ++b)
    {
        const int16_t* p = amy_simple_fill_buffer();
        for (int i = 0; i < AMY_BLOCK_SIZE; ++i) out.push_back((float) p[i * AMY_NCHANS] / 32768.0f);
    }
    return out;
}
void amyDrain(int blocks) { for (int b = 0; b < blocks; ++b) (void) amy_simple_fill_buffer(); }

void amyBoot()
{
    amy_config_t c = amy_default_config();
    c.audio = AMY_AUDIO_IS_NONE; c.midi = AMY_MIDI_IS_NONE;
    c.platform.multicore = 0; c.platform.multithread = 0;
    amy_start(c);
}

void playLoopAndReport(const char* label)
{
    const int seq[6] = { 48, 46, 48, 46, 48, 51 };
    std::printf("\n--- %s ---\n", label);
    for (int loop = 0; loop < 2; ++loop)
        for (int i = 0; i < 6; ++i)
        {
            char on[48], off[48];
            std::snprintf(on,  sizeof on,  "i1n%dl0.787Z", seq[i]);
            std::snprintf(off, sizeof off, "i1n%dl0Z",     seq[i]);
            amy_add_message(on);
            const auto note = amyCapture(21);
            amy_add_message(off);
            amyDrain(43);
            std::printf("  note %2d (midi %d)  attack %6.2f ms%s\n",
                        loop * 6 + i + 1, seq[i], amyAttackMs(note),
                        (loop * 6 + i) == 6 ? "   <-- first REUSED voice" : "");
        }
}
} // namespace

TEST_CASE("AMY's own patch 224 vs the wire AMYplug re-emits for it",
          "[engine][.upstream][emitcmp]")
{
    std::vector<std::string> ourWire;
    {
        juce::ScopedJuceInitialiser_GUI juceInit;
        auto p = makeProcessor(44100.0, 512);
        if (auto* par = p->apvts().getParameter(amyplug::params::id::patchA))
            par->setValueNotifyingHost(par->convertTo0to1(224.0f));
        pump();
        ourWire = p->patch().toWireMessages();
    }   // processor destroyed: AMY is ours again

    amyBoot();
    amy_add_message((char*) "i1iv6K224Z");
    amyDrain(20);
    playLoopAndReport("A) AMY's own factory patch 224");
    amy_stop();

    amyBoot();
    std::printf("\n  (AMYplug re-emits %zu wire messages for this patch)\n", ourWire.size());
    for (auto& m : ourWire) std::printf("    OURS: %s\n", m.c_str());
    for (auto& m : ourWire) amy_add_message((char*) m.c_str());
    amyDrain(20);
    playLoopAndReport("B) the wire AMYplug re-emits (all of it)");
    amy_stop();

    // C) our wire with the analog filter broadcast REMOVED (i1F.../i1R... dropped).
    amyBoot();
    for (auto& m : ourWire)
        if (m.rfind("i1F", 0) != 0 && m.rfind("i1R", 0) != 0)
            amy_add_message((char*) m.c_str());
    amyDrain(20);
    playLoopAndReport("C) our wire WITHOUT the i1F/i1R filter broadcast");
    amy_stop();

    // D) AMY's patch plus ONLY the filter broadcast — the suspect on its own.
    amyBoot();
    amy_add_message((char*) "i1iv6K224Z");
    amy_add_message((char*) "i1F179.93Z");
    amy_add_message((char*) "i1R0.93Z");
    amyDrain(20);
    playLoopAndReport("D) AMY's patch + ONLY the 180 Hz filter");
    amy_stop();

    // E) our wire with the CHORUS line dropped.
    amyBoot();
    for (auto& m : ourWire)
        if (m.rfind("k", 0) != 0) amy_add_message((char*) m.c_str());
    amyDrain(20);
    playLoopAndReport("E) our wire WITHOUT the chorus line");
    amy_stop();

    // F) AMY's patch + ONLY the chorus we broadcast.
    amyBoot();
    amy_add_message((char*) "i1iv6K224Z");
    amy_add_message((char*) "k1.0000,320,0.5000,0.5000Z");
    amyDrain(20);
    playLoopAndReport("F) AMY's patch + ONLY chorus level 1.0");
    amy_stop();
}
