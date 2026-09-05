# Release blocker — DX7 attack degrades with note count

## THE GOAL (the acceptance criterion — everything else is subordinate to this)

> **A working DX7 produces 100% identical notes at identical velocity.**

AMYplug is a digital FM synth. Two note-ons with the same pitch and the same velocity
MUST render **sample-identical audio**. Not "similar attack", not "within some
tolerance" — identical. Anything else is the bug.

This is a **null test**: render note 1 and note N+1 in isolation, subtract, report the
residual in dB. Bit-identical is the target; accept <= -120 dB. It replaces every
attack-time heuristic used earlier in this investigation, because a null test cannot be
fooled by onset detection, window alignment, or peak thresholds — the three things that
produced every false finding here.

_Status: OPEN. Root cause not found. Do not release until the null test passes._

## The symptom (user-confirmed in Ableton Live)

Playing a loop of **separated, non-overlapping** notes on a DX7 factory preset:

| | time to 90% of peak |
| --- | --- |
| note 1 | ~0.5 ms — punchy |
| ~bar 1 | ~6 ms |
| bar 2 onward | ~10 ms — permanently mushy, never recovers |

Measured from the user's own render: `testaudio/AMY-midi-TEST-ATTACK-PHASING-AUDIO.wav`
(Syn-Lead 2, 44.1 kHz), MIDI source `testmidi/AMY-midi-TEST-ATTACK-PHASING.mid`.
**Use these two files** — do not invent a new note pattern.

## Facts established (each one measured or confirmed by the user)

1. **BOTH modes degrade.** Factory-preset selection alone degrades, and To Editor
   degrades. Earlier claim that "Factory is clean" was a harness artifact — wrong.
2. **Voice count changes WHEN, not WHETHER.** `voices = 1` → degrades immediately
   (note 2). `voices = 16` → degrades later. This is the single most discriminating fact.
3. **Buffer size is irrelevant.** User tested 64 samples in Live: identical.
   (An earlier harness result showing buffer dependence was an artifact.)
4. **Reloading the preset restores punch for ~3 notes**, then it degrades again.
   So the bad state is *resettable* and *accumulates with note events*.
5. **Notes do not overlap.** Every note is released before the next.
6. **libamy alone measures clean** — flat 1.2–1.3 ms in every configuration tried:
   1/6/16 voices, patch `K224` vs direct osc config, alternating pitches, 44.1 and
   48 kHz, released and overlapping. So the fault is in AMYplug's use of AMY.

## Ruled out (with measurements — do not re-test these)

- Operator phase reset (`P` messages: 0.00 dB difference, three separate attempts)
- The resampler (swapping Lagrange → polyphase SRC changed nothing)
- `NoteRouter` (bypassing it entirely changed nothing)
- `streamMacrosToBackend` / `streamFmParams` (disabling changed nothing)
- The master stage / our EQ / clipper / FX
- Patch-vs-direct oscillator configuration

## PRIME SUSPECT — operator phase is not reset per note-on

A real DX7 resets every operator's phase at note-on; that coherent phase alignment IS
the punch. If AMY's oscillators free-run, then a voice's FIRST use starts at phase 0
(punchy) and every REUSE inherits whatever phase the oscillators stopped at (arbitrary
attack transient, "mushy", varies note to note).

This fits every observation without exception:

| observation | explained? |
| --- | --- |
| exactly N punchy notes for N voices | yes — each voice is phase-0 exactly once |
| preset reload buys back N punchy notes | yes — reload resets the oscillators |
| buffer size irrelevant | yes |
| non-overlapping notes still affected | yes |
| **attack changes, pitch and decay do not** | yes — this is what phase does |
| the user's own word: "it phases" | yes |

### Why this was wrongly ruled out earlier

The session record says phase was excluded because injecting `P` (phase) messages made
**0.00 dB** difference. That was a **magnitude-domain measurement, which is blind to
phase by construction.** The exclusion is void. Re-test with the null test above.
Same caution applies to every other "ruled out" item measured the same way.

## Secondary hypothesis (only if the null test shows voices differ in more than phase)

Facts 2 and 4 together say: **per-voice state that is fine on a voice's first use and
bad on reuse.** With 1 voice you get 1 good note; with 16 you get ~16.

Most likely mechanism: **our note-offs are not actually freeing AMY's voices**, so the
synth's allocator *steals* a still-held voice instead of taking a free one. AMY may
then glide/crossfade into the new note rather than retriggering the envelope from
zero — which reads exactly as a softened attack. It would be inaudible as a hanging
note if the sustain level is low.

Note-off path today (`src/engine/SoftwareBackend.cpp:236`):

```cpp
void SoftwareBackend::noteOff(int synth, int midiNote)
{
    WireBuilder w; w.synth(synth).note((float) midiNote).velocity(0.0f);
    ...
}
```

i.e. `i<synth>n<note>l0`. Confirm against AMY's source that a synth-scoped velocity-0
actually **releases and frees** the voice, rather than only starting a release while
the voice stays marked in-use.

## Plan

**Gate 0 — the null test exists and is calibrated.** `tools/note_null`: render the same
pitch+velocity twice (note 1 and note N+1), subtract, print residual dB. Calibrate
against the user's own render `testaudio/AMY-midi-TEST-ATTACK-PHASING-AUDIO.wav`:
repeated identical notes in that file must show a LARGE residual (that is the bug being
audible). Nothing downstream counts until this tool is trusted.

**Gate 1 — reproduce offline at the user's numbers.** Render
`testmidi/AMY-midi-TEST-ATTACK-PHASING.mid` through the plugin offline, Syn-Lead 2,
44.1 kHz, **Factory only, never To Editor**. Same residual curve as the DAW render.
*This gate has never been passed — every earlier "harness" result skipped it, which is
exactly why the tests were green and the ears were right.* If offline nulls clean while
Live does not, the difference is host-side and that becomes the hunt.

**Step 2 — the razor.** Voices in {1,2,4,8,16}, same MIDI. Count notes that null against
note 1 before the cliff. Count == voice count -> voice reuse confirmed. Count
independent of voice count -> pivot to Step 6.

**Step 3 — phase, directly.** Compare note 1 and note N+1 for the same pitch/velocity.
If they differ only by a phase relationship (same spectrum, different waveform), it is
the prime suspect and the fix is resetting operator phase at note-on. Establish first
whether AMY resets voice/operator phase per note, from AMY's source — not from memory.

**Step 4 — voice bookkeeping.** Read-only instrumentation (submodule stays pristine):
after every note-on/off dump each voice — free/in-use, owning note, envelope segment,
current amp, oscillator phase. Distinguishes "voice never freed, allocator steals a held
voice and glides" from "freed but state not reset".

**Step 5 — bare-libamy replay.** Replay the byte-exact captured wire with timing into a
standalone libamy program. Fails there -> the wire is the whole story, diff note 1 vs
note N+1. Nulls clean there -> the fault is what the plugin does between blocks
(sysclock vs our timestamps, block chopping, resampler boundaries, param streaming);
bisect the plugin toward the bare program. Both endpoints already build.

**Step 6 — fallback if Step 2 kills voice reuse.** Accumulation with events or time:
sysclock drift against our scheduled event timestamps; per-block envelope re-streaming.
Both were "ruled out" on the discredited measurement, so both get retested.

**Step 7 — fix, prove, regress.** Fix -> re-run Gate 1 -> **mac-release build + zip in
the user's hands, tested with the same MIDI**. No fix is called done on an internal
measurement alone. Then a permanent regression test: play 3x the voice count and assert
every same-pitch/same-velocity note nulls against the first at <= -120 dB. Add its line
to `docs/TESTS.md` with the WHY.

## Rules (each of these produced a false finding in this investigation)

- **Never use a magnitude-domain measurement to test a phase hypothesis.** This voided
  the phase exclusion.
- No mean-abs waveform difference — it is dominated by sub-sample delay.
- No one-note tests. Play the whole loop.
- Explicit target rebuild before every measurement; stale binaries repeatedly reported
  "unchanged".
- No "it's fixed" without a build the user can play.

## Method warnings — these produced multiple false findings this session

- Never judge attack by mean-abs waveform difference; it is dominated by sub-sample delay.
- Align spectral windows to the onset, not to a fixed offset.
- Start onset search at the block start, not at the intended note offset.
- **Rebuild the test target explicitly** after editing sources — stale binaries repeatedly
  gave "unchanged" results.
- One note is not a test. Play the whole loop.

---

# Source-level findings (read from AMY's own code, 2026-09-05)

These are read from `third_party/amy/src`, not measured, so they are not subject to the
measurement artifacts that voided earlier conclusions.

## Confirmed: "after N voices" == "first reuse of a voice"

`instrument.c:_instrument_get_voice()` takes voices from a **FIFO of released voices**;
only when that FIFO is empty does it steal. A note-off returns the voice to the pool
immediately (`_instrument_voice_off`) — **without waiting for the release envelope to
finish**. So with N voices and non-overlapping notes:

- notes 1..N each get a **never-before-used** voice
- note N+1 wraps round-robin to voice 0 — the **first reused** voice

That is exactly the user's boundary. No stealing is involved (released notes always
leave a free voice), so stealing and `synth_delay_ms` are both irrelevant here
(`instrument.c:165` defaults `noteon_delay_ms = 0`, and we never send `id`).

## Ruled out from source — do NOT re-investigate

| candidate | why it's dead |
| --- | --- |
| Operator phase free-running | `P0.25` sets `trigger_phase`; `algorithms.c:103` resets operator phase on every note-on. **Both** AMY's own DX7 factory patches (7x `P0.25` each, `patches.h`) and our `emitFm` (`PatchModel.cpp:207`) set it. |
| Stale `note_off_clock` forcing release | `envelope.c:90` tests `note_on_clock` **first**; a stale note-off clock cannot select the release branch. |
| Silence-stop zeroing filter cutoff (a) | `msynth.filter_logfreq` is recomputed every block (`amy.c:1571`). Transient. |
| Silence-stop forcing resonance 0.7 (b) | `msynth.resonance = synth.resonance` every block (`amy.c:1598`). Transient. |
| Envelope attack starting from a residual | attack segment is `found == 0`, so the `v0` override at `envelope.c:134` does not run; `v0` stays 0 from `envelope.c:56`. Attack always starts at zero. |
| Note-on timing jitter between carrier and operators | `amy.c:2044` keeps `total_samples == total_blocks * AMY_BLOCK_SIZE`; both clocks identical. |

## Side-effect worth knowing (not the bug)

Every AMY note-on quantises to a **256-sample grid** (5.8 ms at 44.1 kHz) — there is no
sample-accurate note timing. This is why changing the Live buffer to 64 changed nothing:
`AMY_BLOCK_SIZE` is 256 regardless of the host buffer.

## Top remaining hypothesis

**A voice is re-triggered while its previous note's release is still sounding**, because
note-off returns the voice to the free pool immediately rather than when it falls silent.
The per-osc state that survives that (amp smoothing `last_amp`, `last_scale`, filter
memory, `SYNTH_INAUDIBLE` status) then colours the new note's attack.

### The one experiment that separates the two remaining possibilities

Set **voices = 1** and play the loop twice:

1. **short gaps** (as now) — release still running when the next note starts
2. **long gaps** — several seconds, so every release fully finishes and the oscillator
   hits the silence-stop at `amy.c:1731` before the next note-on

- Stays punchy with long gaps -> **re-trigger during release**. The fix is ours: hold the
  voice until it falls silent, or force a state reset at note-on.
- Still degrades with long gaps -> pure voice-reuse state, independent of the release.
  Then instrument per-osc state at note-on for voice 0's 1st vs 2nd use and diff it.

This is a 30-second test in Live and it is worth more than any further source reading.

---

# ROOT CAUSE FOUND (2026-09-05) — stale `msynth.last_amp` in AMY

Reproduced in **bare libamy** with no AMYplug code at all — no NoteRouter, no PatchModel,
no resampler, no FX. Test: `tests/VoiceReuseNullTests.cpp`.

```
voices = 1   note 1 = reference, notes 2,3   -53.6 dB
voices = 4   notes 1-4 bit identical,        notes 5-7  -53.6 dB
```

The boundary is **exactly the voice count**, as reported. The difference is confined to
the **first render block** (0-5 ms; bit-identical from 5 ms on), survives a 7-second gap,
and is stable across all later reuses.

Cause: `amy.c:1586` gives a fresh oscillator (`last_amp == 0`) a first block that starts
at the correct amplitude, while a reused oscillator ramps from the residual `last_amp`
frozen when the silence-stop (`amy.c:1731`) marked it INAUDIBLE. That stop zeroes `phase`
but not `last_amp`, and an INAUDIBLE osc no longer renders, so nothing ever clears it.

Full write-up and suggested one-line fix: `docs/upstream/AMY-voice-reuse-last-amp.md`.

## Honest caveat — magnitude

The structure matches the complaint exactly, but the residual in bare libamy is only
-48..-54 dB, with unchanged block energy. That is a real defect and it is in the attack,
but it is not obviously loud enough on its own to be "punchy vs mushy".

**Next step:** run the same null test *through AMYplug* with the real MIDI loop and see
whether our chain (resampler, EQ, clipper, FX, param streaming) amplifies this seed. If
the plugin's residual is far worse than -53 dB, there is a second, additive fault in our
code. If it is about the same, then this AMY bug is the whole story and the fix is upstream.

---

# SOLVED (2026-09-06) — we broadcast Juno's chorus onto every patch

## The cause

`Dx7Import::factoryFxFromWire` adopts the FX a factory patch specifies. **It does not
reset the FX a patch does NOT specify.** Juno patch 0 — where the plugin sits at startup —
ends `x0,0,0k1,,0.5,0.5Z`, i.e. **chorus level 1.0**. DX7 patch 224 specifies no chorus at
all. So selecting the DX7 patch leaves the Juno chorus at full level, and
`PatchModel::toWireMessages()` broadcasts `k1.0000,320,0.5000,0.5000Z` on top of it.

A chorus is a modulated delay line. It smears the onset, and its LFO free-runs, so the
smear differs note to note.

## The isolation (tests/PluginNullTests.cpp, tag `[emitcmp]`)

Same libamy, same notes, same 6 voices, same timing. Only the wire differs:

| | attack, 12 notes |
| --- | --- |
| A) AMY's own `i1iv6K224Z` | **0.63 ms flat** |
| B) the full wire AMYplug sends | 3.9 - 9.4 ms, erratic |
| C) B minus the `i1F`/`i1R` filter broadcast | 3.9 - 9.4 ms — **filter is innocent** |
| D) A plus ONLY the 180 Hz filter | **0.63 ms flat** — filter is innocent |
| E) B minus the chorus line | **0.63 ms flat** — cured |
| F) A plus ONLY `k1.0000,320,0.5,0.5` | 3.9 - 9.4 ms — **reproduces the bug alone** |

## Why the voice-count boundary was a red herring

Bare libamy playing the user's exact loop on 6 voices is **flat at 0.63 ms for all 18
notes** (`[userloop]`), including note 7, the first reused voice. There is no voice-reuse
degradation in AMY. The apparent boundary in the user's render (6 clean notes, then a
constant 5.4 ms from 1.99 s) is the FX smoothing ramp bringing the chorus up to full,
which happens to complete around the 7th note. Every "reset" that restored punch —
switching preset, changing voice count — worked because it forces a rebuild, which
restarts that ramp.

The AMY `last_amp` finding below is real but unrelated to this: -53 dB, no effect on
attack time. Keep the upstream report; it is not this bug.

## The fix

Adoption must be total, not additive: when a factory patch does not specify an effect,
reset that effect to neutral rather than inheriting the previously selected patch's value.
Applies to chorus, reverb, echo and EQ alike — chorus is simply the one with a loud
non-zero default sitting in Juno patch 0.
