# Draft issue for shorepine/amy — overlapping notes get different FM timbre because each voice's operators free-run

**Status: DRAFT. Not submitted.** Measured against AMY 1.2.16 (`dde55aac`), macOS arm64,
`AMY_SAMPLE_RATE` 44100, library mode (`audio=AMY_AUDIO_IS_NONE`, `midi=AMY_MIDI_IS_NONE`).

## Summary

Playing the *same note* on a polyphonic synth gives a **different timbre depending on which
voice it lands on**. Release each note before the next and every attack is byte-identical;
let the notes overlap so the voices cycle and the harmonics move by ~20 dB.

Using the built-in DX7 bank (`i1iv6K224Z` — SYN-LEAD 2), six note-60 note-ons, comparing the
first 4096 samples of each attack. Spectral comparison at harmonics of the sounding pitch, so
a time offset cannot account for it — worst wander of any harmonic across the six:

| | worst harmonic spread |
|---|--:|
| note-off + 120 blocks of silence between notes (**same voice reused**) | **0.00 dB** |
| ~1 block between notes, no release (**six different voices**) | **19.76 dB** |

The first row is the useful control: it shows AMY is perfectly deterministic when a note
reuses a voice. Only crossing voices changes the sound.

## Why we think this happens

`P0.25` on each operator, which `fm.py` bakes into every patch in the factory bank, is
applied **when the patch is loaded** — once, to every voice. After that each voice's
oscillators free-run independently, so by the time voice 4 is allocated its operators sit at
a different phase from voice 1's. In FM the phase relationship between carrier and modulator
*is* the timbre, so the attack transient differs audibly from note to note — on a plucky
patch (E.PIANO, CLAV, MARIMBA) the pluck comes and goes as you play.

A real DX7 starts every note with its operators at a fixed phase, which is why it sounds the
same on every key.

The docs are consistent with this being by design — `docs/synth.md` says oscillator settings
persist across voice reallocation and a patch is applied at setup, not per note-on — so this
is a question rather than a bug report.

## Question

**Is there a supported way to have every voice start a note with its operators at a defined
phase?**

Things we looked at and why they do not seem to answer it:

- `phase` (`P`) sets where in the cycle an oscillator begins, but for non-PCM oscillators the
  docs do not describe it being consumed by a note-on the way they do for PCM
  (*"for PCM oscs, a phase sent with (or before) a note-on ... is consumed by it"*). Sending
  `i1v<n>P0.25` before each note-on made no measurable difference in our tests.
- An osc-addressed message inside a synth applies to that oscillator **in every voice**, so
  we cannot phase-reset the voice that is about to be allocated without also warping the
  voices that are currently sounding — which would disturb held notes.
- `retrigger_mod_source()` is declared in `amy.h` but has no definition, so it cannot be
  called.

Would a per-note phase reset be in scope — for example, treating a patch's `P` the way PCM
already treats it (re-applied when a voice is allocated to a note), or an explicit
"reset oscillator phase on note-on" flag on the synth?

## Reproducing

Boot AMY in library mode, then:

```
i1iv6K224Z                 # 6 voices, factory DX7 patch 224
# repeat six times, capturing 4096 samples after each note-on:
i1n60l1Z                   # ... capture ...
i1n60l0Z                   # release + 120 blocks of silence  -> attacks are identical
# versus: omit the note-off and leave ~1 block between note-ons -> attacks differ
```

We are happy to contribute the probe as a test if that is useful.

## Context

This is from [AMYplug](https://github.com/Mando-369/AMYplug), an AU/VST3 plugin that hosts
AMY in a DAW. Thanks for AMY — it is a pleasure to build on.
