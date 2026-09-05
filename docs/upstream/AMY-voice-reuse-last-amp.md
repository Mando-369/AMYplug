# AMY: a reused voice does not render identically to a fresh one (stale `msynth.last_amp`)

_Draft for shorepine/amy — NOT yet submitted._

## Summary

A synth with N voices renders the first N note-ons correctly, and **every note-on after
that differs** from the equivalent fresh-voice note — same patch, same pitch, same
velocity. The difference is confined to the **first render block** of the note, i.e. the
attack transient, which on a percussive DX7 patch is exactly the part that carries the
character of the sound.

## Reproduction

DX7 factory patch 224 (SYN-LEAD 2), one note repeated at identical pitch and velocity,
fully released between each. Left channel captured from `amy_simple_fill_buffer()`, each
note nulled against the first (residual energy relative to note 1):

```
voices = 1
  note 1   null vs note 1   -300.0 dB      <- reference
  note 2   null vs note 1    -53.6 dB
  note 3   null vs note 1    -53.6 dB

voices = 4
  note 1..4   null vs note 1   -300.0 dB   <- all four fresh voices: bit identical
  note 5..7   null vs note 1    -53.6 dB   <- every reused voice
```

The boundary is exactly the voice count. Notes 2 and 3 are **bit-identical to each
other**, so there are precisely two states: "voice never used" and "voice reused".

Where the difference lives:

```
note2 vs note1   full -53.6 dB | 0-5ms -36.7 | 5-20ms -300.0 | 20-100ms -300.0 | 100ms+ -300.0
```

Everything from 5 ms onward is bit-identical. 5 ms is one `AMY_BLOCK_SIZE` (256 samples)
at 44.1 kHz, so the difference is exactly the **first block**.

Not release-related: increasing the silence between notes from 1.2 s to 7 s changes
nothing (-53.6 dB either way). Also reproduces when the voice is reused for other pitches
in between (melodic loop 60-62-64-65-60, first vs last note 60: -48.4 dB at 1 voice).

Block energy is unchanged (rms ratio 1.000), so this is a waveform/phase difference in
the first block rather than a level change.

## Cause

`amy.c:1586`, in `hold_and_modify()`:

```c
// Prevent hard-off on transition to release by updating last_amp only for nonzero new_last_amp.
if (msynth[osc]->last_amp == 0) {
    msynth[osc]->last_amp = new_amp;
}
```

A **fresh** oscillator has `last_amp == 0`, so it is set to `new_amp` and the first block
starts at the correct amplitude — no ramp.

A **reused** oscillator does not. When the previous note fell silent, the silence-stop at
`amy.c:1731` marked it `SYNTH_INAUDIBLE`:

```c
synth[osc_to_stop]->status = SYNTH_INAUDIBLE;
msynth[osc_to_stop]->filter_logfreq = 0;
msynth[osc_to_stop]->resonance = 0.7f;
synth[osc_to_stop]->phase = 0;          // phase IS reset here
```

`phase` is zeroed but `last_amp` is not, and once the oscillator stops rendering,
`last_amp` (written only in the render functions, e.g. `oscillators.c:297`, `:424`) is
frozen at its final non-zero residual. On the next note-on it is still non-zero, so the
branch above does not fire and the first block interpolates from that stale residual.

## Suggested fix

Zero `last_amp` in the same place the phase is already zeroed (`amy.c:1743`):

```c
synth[osc_to_stop]->phase = 0;
msynth[osc_to_stop]->last_amp = 0;   // else the next note ramps from a stale residual
```

Belt and braces would also clear it on note-on, in both the event path (`amy.c:1416` ff)
and `note_on_mod()` (`algorithms.c:99`), since FM operators are triggered only through the
latter.

## Related asymmetry noticed while investigating (separate, may be benign)

`note_on_mod()` sets `note_on_clock` but never does the
`AMY_UNSET(synth[osc]->note_off_clock)` that the main note-on path performs at
`amy.c:1432` ("Most recent note event is not note-off"). FM operator oscillators
therefore carry a stale `note_off_clock`, which makes `OSC_IN_RELEASE(osc)` true for a
sounding operator. It appears harmless today only because operators have status
`SYNTH_IS_ALGO_SOURCE` and are skipped by the render loop's `SYNTH_AUDIBLE` gate
(`amy.c:1763`), so they never reach the `OSC_IN_RELEASE` test at `amy.c:1731`.

## Why this matters

For a DX7-style patch the first block *is* the attack. "Every note sounds the same at the
same velocity" is a basic property of a digital FM synth, and it currently holds only for
the first N notes after a patch load.
