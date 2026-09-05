# Release blocker — DX7 attack degrades with note count

_Status: OPEN. Root cause not found. Do not release until fixed._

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

## The live hypothesis (NOT yet tested)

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

## Next experiment (highest information per unit effort)

Instrument the harness to dump **AMY's voice allocation state** (which voices the
synth considers in-use, and each voice's envelope segment) after every note-on and
note-off across the full test loop. If voices are never returned to the free pool,
that is the bug and it is ours.

Fallback bisect: the harness (the plugin) reproduces; bare libamy does not. Strip the
harness toward the bare libamy test one difference at a time until the degradation
disappears. Both endpoints already exist and work.

## Method warnings — these produced multiple false findings this session

- Never judge attack by mean-abs waveform difference; it is dominated by sub-sample delay.
- Align spectral windows to the onset, not to a fixed offset.
- Start onset search at the block start, not at the intended note offset.
- **Rebuild the test target explicitly** after editing sources — stale binaries repeatedly
  gave "unchanged" results.
- One note is not a test. Play the whole loop.
