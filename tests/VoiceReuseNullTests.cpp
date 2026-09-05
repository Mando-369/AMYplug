// SPDX-License-Identifier: AGPL-3.0-or-later OR MIT
//
// THE acceptance criterion, applied at the AMY level:
//
//     A working DX7 produces 100% identical notes at identical velocity.
//
// This plays the SAME note at the SAME velocity repeatedly on DX7 factory patch 224
// (SYN-LEAD 2), fully released between each, and nulls every note against the first.
// It involves NO AMYplug code — no NoteRouter, no PatchModel, no resampler, no FX.
//
// It answers exactly one question: does bare libamy break the identical-notes rule
// when a voice is REUSED? The reported symptom is that the first N notes are punchy
// for an N-voice synth and note N+1 onward is not, so the test runs N+3 notes at
// N = 1 and N = 4 and prints the null depth and attack time for each.
//
// A null test is used deliberately: unlike attack-time heuristics it cannot be fooled
// by onset detection, window alignment or peak thresholds.
#include <catch2/catch_test_macros.hpp>
#include <algorithm>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <vector>
#include <utility>

extern "C" {
#include "amy.h"
}

namespace
{
std::vector<float> capture(int blocks)
{
    std::vector<float> out;
    out.reserve((size_t) blocks * AMY_BLOCK_SIZE);
    for (int b = 0; b < blocks; ++b)
    {
        const int16_t* p = amy_simple_fill_buffer();
        for (int i = 0; i < AMY_BLOCK_SIZE; ++i)
            out.push_back((float) p[i * AMY_NCHANS] / 32768.0f);   // left channel
    }
    return out;
}

void drain(int blocks) { for (int b = 0; b < blocks; ++b) (void) amy_simple_fill_buffer(); }

double rmsOf(const std::vector<float>& v)
{
    double s = 0.0; for (float x : v) s += (double) x * (double) x;
    return v.empty() ? 0.0 : std::sqrt(s / (double) v.size());
}

// Null depth of b against a in dB relative to a's energy. -300 == bit identical.
double nullDb(const std::vector<float>& a, const std::vector<float>& b)
{
    const size_t n = std::min(a.size(), b.size());
    double d = 0.0, r = 0.0;
    for (size_t i = 0; i < n; ++i)
    {
        const double e = (double) a[i] - (double) b[i];
        d += e * e; r += (double) a[i] * (double) a[i];
    }
    if (r <= 0.0) return 0.0;
    if (d <= 0.0) return -300.0;
    return 10.0 * std::log10(d / r);
}

// ms from the start of the note to the first sample reaching 90% of its peak.
double attackMs(const std::vector<float>& v)
{
    double peak = 0.0;
    for (float x : v) peak = std::max(peak, (double) std::fabs(x));
    if (peak <= 0.0) return -1.0;
    for (size_t i = 0; i < v.size(); ++i)
        if (std::fabs((double) v[i]) >= 0.9 * peak)
            return 1000.0 * (double) i / (double) AMY_SAMPLE_RATE;
    return -1.0;
}

void startAmy()
{
    amy_config_t c = amy_default_config();
    c.audio = AMY_AUDIO_IS_NONE;
    c.midi  = AMY_MIDI_IS_NONE;
    c.platform.multicore   = 0;
    c.platform.multithread = 0;
    amy_start(c);
}
} // namespace

// Null depth over a sample window [from, to).
double nullDbWindow(const std::vector<float>& a, const std::vector<float>& b, size_t from, size_t to)
{
    const size_t n = std::min(std::min(a.size(), b.size()), to);
    double d = 0.0, r = 0.0;
    for (size_t i = from; i < n; ++i)
    {
        const double e = (double) a[i] - (double) b[i];
        d += e * e; r += (double) a[i] * (double) a[i];
    }
    if (r <= 0.0) return 0.0;
    if (d <= 0.0) return -300.0;
    return 10.0 * std::log10(d / r);
}

TEST_CASE("where the reuse difference lives, and whether a long gap cures it", "[engine][.upstream][nullwindow]")
{
    constexpr int kNoteBlocks = 60;
    for (int relBlocks : { 200, 1200 })    // ~1.2 s vs ~7 s of silence between notes
    {
        startAmy();
        amy_add_message((char*) "i1iv1K224Z");
        drain(20);
        std::vector<std::vector<float>> notes;
        for (int n = 0; n < 3; ++n)
        {
            amy_add_message((char*) "i1n60l1Z");
            notes.push_back(capture(kNoteBlocks));
            amy_add_message((char*) "i1n60l0Z");
            drain(relBlocks);
        }
        const double sr = (double) AMY_SAMPLE_RATE;
        auto ms = [sr] (double m) { return (size_t) (m * sr / 1000.0); };
        std::printf("\n--- 1 voice, gap %.1f s ---\n", relBlocks * (double) AMY_BLOCK_SIZE / sr);
        std::printf("  note2 vs note1  full %6.1f dB | 0-5ms %6.1f | 5-20ms %6.1f | 20-100ms %6.1f | 100ms+ %6.1f\n",
                    nullDb(notes[0], notes[1]),
                    nullDbWindow(notes[0], notes[1], 0, ms(5)),
                    nullDbWindow(notes[0], notes[1], ms(5), ms(20)),
                    nullDbWindow(notes[0], notes[1], ms(20), ms(100)),
                    nullDbWindow(notes[0], notes[1], ms(100), notes[0].size()));
        std::printf("  note3 vs note2  full %6.1f dB   (is the reused state stable?)\n",
                    nullDb(notes[1], notes[2]));
        amy_stop();
    }
}

TEST_CASE("the reuse difference is in the FIRST BLOCK of the note", "[engine][.upstream][firstblock]")
{
    startAmy();
    amy_add_message((char*) "i1iv1K224Z");
    drain(20);
    std::vector<std::vector<float>> notes;
    for (int n = 0; n < 3; ++n)
    {
        amy_add_message((char*) "i1n60l1Z");
        notes.push_back(capture(60));
        amy_add_message((char*) "i1n60l0Z");
        drain(200);
    }
    auto blockStats = [] (const std::vector<float>& v, size_t from, size_t to)
    {
        double pk = 0.0, ss = 0.0; size_t n = 0;
        for (size_t i = from; i < std::min(to, v.size()); ++i)
        { pk = std::max(pk, (double) std::fabs(v[i])); ss += (double) v[i] * v[i]; ++n; }
        return std::pair<double,double>{ pk, n ? std::sqrt(ss / (double) n) : 0.0 };
    };
    std::printf("\n--- first-block energy, 1 voice, patch 224 ---\n");
    for (int blk = 0; blk < 3; ++blk)
    {
        const size_t a = (size_t) blk * AMY_BLOCK_SIZE, b = a + AMY_BLOCK_SIZE;
        auto s1 = blockStats(notes[0], a, b);
        auto s2 = blockStats(notes[1], a, b);
        std::printf("  block %d (%4.1f-%4.1f ms)  note1 peak %.5f rms %.5f | note2 peak %.5f rms %.5f | rms ratio %.3f\n",
                    blk, 1000.0 * a / (double) AMY_SAMPLE_RATE, 1000.0 * b / (double) AMY_SAMPLE_RATE,
                    s1.first, s1.second, s2.first, s2.second,
                    s1.second > 0 ? s2.second / s1.second : 0.0);
    }
    amy_stop();
}

TEST_CASE("a melodic loop: does note 60 render the same the second time round", "[engine][.upstream][melodic]")
{
    // Closer to the real complaint: the voice is reused for DIFFERENT pitches in between,
    // then comes back to the original note. Same pitch, same velocity => must be identical.
    const char* seq[] = { "i1n60l1Z", "i1n62l1Z", "i1n64l1Z", "i1n65l1Z", "i1n60l1Z" };
    const char* off[] = { "i1n60l0Z", "i1n62l0Z", "i1n64l0Z", "i1n65l0Z", "i1n60l0Z" };
    for (int voices : { 1, 4 })
    {
        startAmy();
        char msg[64];
        std::snprintf(msg, sizeof msg, "i1iv%dK224Z", voices);
        amy_add_message(msg);
        drain(20);
        std::vector<std::vector<float>> notes;
        for (int n = 0; n < 5; ++n)
        {
            amy_add_message((char*) seq[n]);
            notes.push_back(capture(60));
            amy_add_message((char*) off[n]);
            drain(200);
        }
        std::printf("\n--- melodic loop 60-62-64-65-60, voices=%d ---\n", voices);
        std::printf("  last note 60 vs first note 60: %7.1f dB\n", nullDb(notes[0], notes[4]));
        amy_stop();
    }
}

TEST_CASE("the user's exact loop in bare libamy: 6 voices, notes 48/46/51, vel 100",
          "[engine][.upstream][userloop]")
{
    // testmidi/AMY-midi-TEST-ATTACK-PHASING.mid played three times through, on the same
    // 6-voice DX7 SYN-LEAD 2 the user rendered. Their render shows attack 0.63 ms for
    // notes 1-6 and 5.4 ms from note 7 on. If bare libamy shows the same cliff at the
    // same place, AMY's stale last_amp is the whole story and nothing in AMYplug is at fault.
    const int seq[6] = { 48, 46, 48, 46, 48, 51 };
    startAmy();
    amy_add_message((char*) "i1iv6K224Z");     // 6 voices, the plugin's default
    drain(20);

    std::vector<std::vector<float>> notes;
    for (int loop = 0; loop < 3; ++loop)
        for (int i = 0; i < 6; ++i)
        {
            char on[48], off[48];
            std::snprintf(on,  sizeof on,  "i1n%dl0.787Z", seq[i]);   // MIDI vel 100 / 127
            std::snprintf(off, sizeof off, "i1n%dl0Z",     seq[i]);
            amy_add_message(on);
            notes.push_back(capture(21));       // ~125 ms held, as in the MIDI
            amy_add_message(off);
            drain(43);                          // ~250 ms gap, as in the MIDI
        }

    std::printf("\n--- user's loop, bare libamy, 6 voices, patch 224 ---\n");
    for (size_t i = 0; i < notes.size(); ++i)
        std::printf("  note %2zu (midi %d)  attack %6.2f ms%s\n",
                    i + 1, seq[i % 6], attackMs(notes[i]),
                    i == 6 ? "   <-- first REUSED voice" : "");
    amy_stop();
}

TEST_CASE("bare libamy renders identical notes when a voice is reused", "[engine][.upstream][nulltest]")
{
    constexpr int kNoteBlocks = 60;    // ~350 ms of held note
    constexpr int kRelBlocks  = 200;   // ~1.16 s, long enough to fully release

    for (int voices : { 1, 4 })
    {
        startAmy();
        char msg[64];
        std::snprintf(msg, sizeof msg, "i1iv%dK224Z", voices);   // synth 1, N voices, DX7 SYN-LEAD 2
        amy_add_message(msg);
        drain(20);

        std::vector<std::vector<float>> notes;
        for (int n = 0; n < voices + 3; ++n)
        {
            amy_add_message((char*) "i1n60l1Z");     // same note, same velocity, every time
            notes.push_back(capture(kNoteBlocks));
            amy_add_message((char*) "i1n60l0Z");
            drain(kRelBlocks);                        // fully released before the next
        }

        std::printf("\n--- bare libamy, patch 224 (DX7 SYN-LEAD 2), voices=%d ---\n", voices);
        for (size_t i = 0; i < notes.size(); ++i)
            std::printf("  note %2zu   attack %6.2f ms   null vs note 1 %8.1f dB   rms %.5f\n",
                        i + 1, attackMs(notes[i]),
                        i == 0 ? -300.0 : nullDb(notes[0], notes[i]), rmsOf(notes[i]));

        // The criterion. Every note is the same pitch and velocity, so every note must
        // be the same audio. Reported as a soft check first so the printout above is
        // always visible, then asserted.
        for (size_t i = 1; i < notes.size(); ++i)
            CHECK(nullDb(notes[0], notes[i]) < -60.0);

        amy_stop();
    }
}
