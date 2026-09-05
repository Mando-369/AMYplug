// SPDX-License-Identifier: AGPL-3.0-or-later OR MIT
#include "AmyPlugProcessor.h"
#include "AmyPlugEditor.h"
#include "engine/SoftwareBackend.h"
#include "engine/HardwareBackend.h"
#include "engine/EngineOwnership.h"
#include "engine/AmyWire.h"
#include "state/Dx7Import.h"
#include "state/Dx7Envelope.h"   // DX7 4R/4L EG -> AMY breakpoints (RT-safe C variant)
#include "state/Dx7Lfo.h"        // DX7 LFO -> AMY (speed/wave/PMS+PMD/AMD conversions)
#include "state/Dx7Osc.h"        // DX7 operator freq/level -> AMY (Coarse/Fine/Detune/Level)
#include "state/AnalogLfo.h"     // Juno LFO modes (Poly/Free/Key/Sync) + tempo-sync math
#include "BuiltinPatchNames.h"   // kBuiltinPatchCommands / kBuiltinPatchCount (generated)
#include <cstdio>
#include <cstring>
#include <cmath>

namespace amyplug
{
AmyPlugProcessor::AmyPlugProcessor()
    : juce::AudioProcessor(BusesProperties()
          .withOutput("Output", juce::AudioChannelSet::stereo(), true)),
      state(*this, nullptr, "AMYPLUG", params::createLayout())
{
    software = std::make_unique<SoftwareBackend>();
    hardware = std::make_unique<HardwareBackend>();
    active     = software.get();
    activeKind = IAmyBackend::Kind::Software;

    cacheParamPointers();

    // Structural params (need a full synth rebuild) are listened to; continuous
    // macros are polled on the audio thread (streamMacrosToBackend) instead.
    state.addParameterListener(params::id::mode,      this);
    state.addParameterListener(params::id::patchA,    this);
    state.addParameterListener(params::id::numVoices, this);
    // Structural changes rebuild the osc graph (a wave/filter-type restructure is
    // unsafe to stream live — it can race the engine-switch rebuild and hit an
    // oscillator that isn't set up yet). Continuous params stream live.
    for (auto* id : { params::id::engine, params::id::oscAWave, params::id::oscBWave,
                      params::id::oscCWave, params::id::oscDWave,
                      params::id::lfoWave, params::id::vcfType,
                      params::id::fmAlgorithm,    // FM: routing change → rebuild
                      params::id::fmLfoSpeed, params::id::fmLfoWave,   // FM LFO wiring → rebuild
                      params::id::fmLfoPmd,   params::id::fmLfoAmd, params::id::fmLfoPms,
                      params::id::voiceMode,      // Mono/Legato rebuild the synth to 1 voice
                      params::id::unisonVoices }) // unison count changes the osc count → rebuild
        state.addParameterListener(id, this);
    // FM operator freq MODE: ratio<->fixed swaps the wire field (I vs f), so rebuild.
    // AMS gates the LFO tremolo (an amp-coef restructure), so it's STRUCTURAL (rebuild).
    // Coarse/Fine/Detune, Output Level and Velocity Sensitivity are NOT structural — they
    // stream live (ratio/Hz and amp-const updates; Vel scales the operator level per the
    // note-on velocity in streamFmParams), so adjusting them never drops audio.
    for (int op = 1; op <= PatchModel::kFmOps; ++op)
    {
        state.addParameterListener(params::id::fmOp(op, "fixed"),  this);
        state.addParameterListener(params::id::fmOp(op, "ams"),    this);
    }
    // NOTE: unisonDetune is deliberately NOT structural — it only re-tunes existing
    // oscillators, which streamAnalogParams does live (no rebuild → no dropout).

    // Dirty mark: every parameter a preset owns. Excluded: `mode` (Software/Hardware is
    // where the sound comes from, not what it is), the bend range (a performance setting
    // no preset carries), and `patchA` — that one IS the identity: moving it means "load
    // this factory patch", which parameterChanged handles by re-pointing the identity and
    // clearing the mark. Registering the watcher on it too would set the mark straight
    // back, because listeners fire in registration order.
    for (auto* p : getParameters())
        if (auto* r = dynamic_cast<juce::RangedAudioParameter*>(p))
            if (r->paramID != params::id::mode && r->paramID != params::id::pitchBendRange
                && r->paramID != params::id::patchA)
                dirtyWatcher.watch(*r);

    // A fresh instance is "on" whatever factory patch the parameters default to — that is
    // what the browser showed before identity existed, so keep it.
    if (auto* p = state.getRawParameterValue(params::id::patchA))
        loadedFactory.store((int) std::lround(p->load()), std::memory_order_relaxed);
}

void AmyPlugProcessor::cacheParamPointers()
{
    mCutoff.ptr  = state.getRawParameterValue(params::id::filterCutoff);
    mReso.ptr    = state.getRawParameterValue(params::id::filterReso);
    mVolume.ptr  = state.getRawParameterValue(params::id::masterVolume);
    mReverb.ptr  = state.getRawParameterValue(params::id::reverb);
    mChorus.ptr  = state.getRawParameterValue(params::id::chorus);
    mEcho.ptr    = state.getRawParameterValue(params::id::echo);
    mAttack.ptr  = state.getRawParameterValue(params::id::ampAttack);
    mDecay.ptr   = state.getRawParameterValue(params::id::ampDecay);
    mSustain.ptr = state.getRawParameterValue(params::id::ampSustain);
    mRelease.ptr = state.getRawParameterValue(params::id::ampRelease);
    pBendRange   = state.getRawParameterValue(params::id::pitchBendRange);
    pPatch       = state.getRawParameterValue(params::id::patchA);
    pEngine      = state.getRawParameterValue(params::id::engine);
    pVoiceMode   = state.getRawParameterValue(params::id::voiceMode);
    pMode        = state.getRawParameterValue(params::id::mode);
    pClipDrive   = state.getRawParameterValue(params::id::clipDrive);
    pBcFreq      = state.getRawParameterValue(params::id::bcFreq);
    pBcBits      = state.getRawParameterValue(params::id::bcBits);
    pOutputGain  = state.getRawParameterValue(params::id::outputGain);
    pEqLow       = state.getRawParameterValue(params::id::eqLow);
    pEqMid       = state.getRawParameterValue(params::id::eqMid);
    pEqHigh      = state.getRawParameterValue(params::id::eqHigh);

    mVcfKbd.ptr    = state.getRawParameterValue(params::id::vcfKbd);
    mVcfEnv.ptr    = state.getRawParameterValue(params::id::vcfEnv);
    mLfoFreq.ptr   = state.getRawParameterValue(params::id::lfoFreq);
    mLfoPitch.ptr  = state.getRawParameterValue(params::id::lfoToPitch);
    mLfoPwm.ptr    = state.getRawParameterValue(params::id::lfoToPwm);
    mLfoFilter.ptr = state.getRawParameterValue(params::id::lfoToFilter);
    pLfoMode       = state.getRawParameterValue(params::id::lfoMode);
    pLfoSyncRate   = state.getRawParameterValue(params::id::lfoSyncRate);
    mOscADuty.ptr  = state.getRawParameterValue(params::id::oscADuty);
    mOscALevel.ptr = state.getRawParameterValue(params::id::oscALevel);
    mOscBDuty.ptr  = state.getRawParameterValue(params::id::oscBDuty);
    mOscBLevel.ptr = state.getRawParameterValue(params::id::oscBLevel);
    mOscAFreq.ptr  = state.getRawParameterValue(params::id::oscAFreq);
    mOscBFreq.ptr  = state.getRawParameterValue(params::id::oscBFreq);
    mOscACoarse.ptr = state.getRawParameterValue(params::id::oscACoarse);
    mOscAFine.ptr   = state.getRawParameterValue(params::id::oscAFine);
    mOscBCoarse.ptr = state.getRawParameterValue(params::id::oscBCoarse);
    mOscBFine.ptr   = state.getRawParameterValue(params::id::oscBFine);
    mOscCDuty.ptr  = state.getRawParameterValue(params::id::oscCDuty);
    mOscCLevel.ptr = state.getRawParameterValue(params::id::oscCLevel);
    mOscDDuty.ptr  = state.getRawParameterValue(params::id::oscDDuty);
    mOscDLevel.ptr = state.getRawParameterValue(params::id::oscDLevel);
    mOscCFreq.ptr  = state.getRawParameterValue(params::id::oscCFreq);
    mOscDFreq.ptr  = state.getRawParameterValue(params::id::oscDFreq);
    mOscCCoarse.ptr = state.getRawParameterValue(params::id::oscCCoarse);
    mOscCFine.ptr   = state.getRawParameterValue(params::id::oscCFine);
    mOscDCoarse.ptr = state.getRawParameterValue(params::id::oscDCoarse);
    mOscDFine.ptr   = state.getRawParameterValue(params::id::oscDFine);
    mGlide.ptr      = state.getRawParameterValue(params::id::glide);
    mUnisonDetune.ptr = state.getRawParameterValue(params::id::unisonDetune);
    pUnisonVoices     = state.getRawParameterValue(params::id::unisonVoices);
    mVcfA.ptr      = state.getRawParameterValue(params::id::vcfAttack);
    mVcfD.ptr      = state.getRawParameterValue(params::id::vcfDecay);
    mVcfS.ptr      = state.getRawParameterValue(params::id::vcfSustain);
    mVcfR.ptr      = state.getRawParameterValue(params::id::vcfRelease);
    mEqLow.ptr     = state.getRawParameterValue(params::id::eqLow);
    mEqMid.ptr     = state.getRawParameterValue(params::id::eqMid);
    mEqHigh.ptr    = state.getRawParameterValue(params::id::eqHigh);
    // FX switches: gate the LEVEL macro of each bus effect (size/rate/etc. are inert at
    // level 0) and all three EQ gains.
    pReverbOn = state.getRawParameterValue(params::id::reverbOn);
    pChorusOn = state.getRawParameterValue(params::id::chorusOn);
    pEchoOn   = state.getRawParameterValue(params::id::echoOn);
    pEqOn     = state.getRawParameterValue(params::id::eqOn);
    pCrushOn  = state.getRawParameterValue(params::id::crushOn);
    pClipOn   = state.getRawParameterValue(params::id::clipOn);
    mReverb.on = pReverbOn; mChorus.on = pChorusOn; mEcho.on = pEchoOn;
    mEqLow.on = mEqMid.on = mEqHigh.on = pEqOn;          // off values default to 0 = flat
    mReverbSize.ptr  = state.getRawParameterValue(params::id::reverbSize);
    mReverbDamp.ptr  = state.getRawParameterValue(params::id::reverbDamping);
    mChorusRate.ptr  = state.getRawParameterValue(params::id::chorusRate);
    mChorusDepth.ptr = state.getRawParameterValue(params::id::chorusDepth);
    mEchoTime.ptr    = state.getRawParameterValue(params::id::echoTime);
    mEchoFb.ptr      = state.getRawParameterValue(params::id::echoFeedback);
    mEchoTone.ptr    = state.getRawParameterValue(params::id::echoTone);

    pAlgorithm     = state.getRawParameterValue(params::id::fmAlgorithm);
    mFmFeedback.ptr = state.getRawParameterValue(params::id::fmFeedback);
    for (int e = 0; e < 4; ++e)
    {
        mFmPitchRate[e].ptr  = state.getRawParameterValue(params::id::fmPitchEg('r', e + 1));
        mFmPitchLevel[e].ptr = state.getRawParameterValue(params::id::fmPitchEg('l', e + 1));
    }
    for (int i = 0; i < PatchModel::kFmOps; ++i)
    {
        const int op = i + 1;
        pFmCoarse[i] = state.getRawParameterValue(params::id::fmOp(op, "coarse"));
        pFmFine[i]   = state.getRawParameterValue(params::id::fmOp(op, "fine"));
        pFmDetune[i] = state.getRawParameterValue(params::id::fmOp(op, "detune"));
        mFmOutLevel[i].ptr = state.getRawParameterValue(params::id::fmOp(op, "outlvl"));
        for (int e = 0; e < 4; ++e)
        {
            mFmEgRate[i][e].ptr  = state.getRawParameterValue(params::id::fmOp(op, ("r" + juce::String(e + 1)).toRawUTF8()));
            mFmEgLevel[i][e].ptr = state.getRawParameterValue(params::id::fmOp(op, ("l" + juce::String(e + 1)).toRawUTF8()));
        }
        pFmFixed[i]     = state.getRawParameterValue(params::id::fmOp(op, "fixed"));
        pFmAms[i]       = state.getRawParameterValue(params::id::fmOp(op, "ams"));
        pFmVel[i]       = state.getRawParameterValue(params::id::fmOp(op, "vel"));
    }
    pFmLfoSpeed = state.getRawParameterValue(params::id::fmLfoSpeed);
    pFmLfoWave  = state.getRawParameterValue(params::id::fmLfoWave);
    pFmLfoPmd   = state.getRawParameterValue(params::id::fmLfoPmd);
    pFmLfoAmd   = state.getRawParameterValue(params::id::fmLfoAmd);
    pFmLfoPms   = state.getRawParameterValue(params::id::fmLfoPms);
    pFmTranspose = state.getRawParameterValue(params::id::fmTranspose);
}

bool AmyPlugProcessor::engineIsAnalog() const
{
    return pEngine != nullptr
        && (int) std::lround(pEngine->load(std::memory_order_relaxed)) == 1;   // 1 = Analog
}

bool AmyPlugProcessor::engineIsFM() const
{
    return pEngine != nullptr
        && (int) std::lround(pEngine->load(std::memory_order_relaxed)) == 2;   // 2 = FM
}

AmyPlugProcessor::~AmyPlugProcessor()
{
    // Detach the dirty watcher before the parameters it listens to go away.
    for (auto* p : getParameters()) p->removeListener(&dirtyWatcher);
    // Free the global tokens so another still-loaded instance can grab the engine / board.
    engineown::releaseSoftware(this);
    engineown::releaseHardware(this);
}

void AmyPlugProcessor::prepareToPlay(double sampleRate, int samplesPerBlock)
{
    lastSampleRate = sampleRate;
    lastBlockSize  = samplesPerBlock;
    hardware->prepare(sampleRate, samplesPerBlock);
    // In Hardware mode do NOT boot the software AMY engine: AMY is a single global
    // instance shared by every plugin instance, so a hardware instance holding it
    // would collide with a real Software instance (you'd hear its engine in parallel).
    if (activeKind == IAmyBackend::Kind::Software)
    {
        software->prepare(sampleRate, samplesPerBlock);
        engineown::claimSoftwareIfFree(this);   // grab the engine early if it's free
    }
    else
        software->release();
    router.prepare();
    eq.prepare(sampleRate);
    if (pBcFreq) crush.setFreqHz(pBcFreq->load());
    if (pBcBits) crush.setBits(pBcBits->load());
    crush.prepare(sampleRate);
    if (pClipDrive) clip.setDriveDb(pClipDrive->load());
    clip.setOutputDb(0.0f);          // ceiling at 0 dBFS (also a safety limiter)
    clip.prepare(sampleRate);
    outGainCurrent = pOutputGain ? juce::Decibels::decibelsToGain(pOutputGain->load()) : 1.0f;
    // Bus-FX smoothing ~25 ms — stops fast Echo Time / EQ moves from crackling. It
    // does NOT stop the pop when a level hits exactly 0: AMY bypasses the effect on
    // the final ->0 step (no internal ramp), so the click is unavoidable from here.
    // See ROADMAP: replacing AMY's bus effects with host-side DSP fixes both that and
    // the echo's single-filter limitation.
    const double blockSec = (sampleRate > 0.0 ? (double) samplesPerBlock / sampleRate : 0.01);
    fxSmoothCoef = (float) juce::jlimit(0.02, 1.0, 1.0 - std::exp(-blockSec / 0.025));
    rebuildEngineFromModel();
}

void AmyPlugProcessor::releaseResources()
{
    software->release();
    hardware->release();
}

bool AmyPlugProcessor::isBusesLayoutSupported(const BusesLayout& layouts) const
{
    const auto out = layouts.getMainOutputChannelSet();
    return out == juce::AudioChannelSet::stereo() || out == juce::AudioChannelSet::mono();
}

void AmyPlugProcessor::processBlock(juce::AudioBuffer<float>& buffer, juce::MidiBuffer& midi)
{
    juce::ScopedNoDenormals noDenormals;

    // Single-owner arbitration: AMY is one global engine. Only the owning instance
    // may render/stream. A non-owner (e.g. a duplicated track) stays fully silent and
    // touches nothing global — no notes, no wires, no render — so it can't corrupt the
    // owner or double-pull the sample clock. When the engine is free (owner gone) the
    // first block to run here claims it and rebuilds AMY from this instance's model.
    if (activeKind == IAmyBackend::Kind::Software)
    {
        const bool own = engineown::claimSoftwareIfFree(this);
        if (! own)
        {
            wasSoftwareOwner = false;
            buffer.clear();
            midi.clear();
            return;   // another instance owns the engine — silence
        }
        if (! wasSoftwareOwner)
        {
            // Just acquired it: AMY may hold the previous owner's state. Rebuild from
            // our model (async, off the audio thread) and emit one silent block.
            wasSoftwareOwner = true;
            triggerAsyncUpdate();
            buffer.clear();
            midi.clear();
            return;
        }
    }

    // Hardware mode is single-owner too, and ownership means actually holding the board's
    // serial connection (applyHardwareConnection). If we're in Hardware mode but don't own
    // the board, stay fully idle — no notes, so two instances can't stack the same note into
    // clipping/"bitcrush" — and periodically ask the message thread to (re)try connecting, so
    // when the board frees up (previous owner disconnected / went Software) we grab it.
    if (activeKind == IAmyBackend::Kind::Hardware && ! engineown::ownsHardware(this))
    {
        hwRetryAccum += buffer.getNumSamples();
        if (hwRetryAccum >= lastSampleRate * 0.5) { hwRetryAccum = 0.0; triggerAsyncUpdate(); }
        buffer.clear(); midi.clear();
        return;
    }

    // Honour a pending Panic from the UI before anything else.
    if (panicRequested.exchange(false))
        router.allNotesOff(active);

    // A structural rebuild reset AMY's voices; flush the note tracker to match, so a
    // held note doesn't desync into a phantom (stuck) note across an engine/patch/
    // voice-mode switch. (allNotesOff also fully clears the mono/legato stacks.)
    // Skip the work when nothing is sounding: a param-fuzz storm rebuilds every block,
    // and allNotesOff sends an AMY reset wire each time — pure overhead when there are
    // no notes to flush. anyActive()==false guarantees nothing is tracked (a non-empty
    // mono held-stack always keeps its top note sounding), so this is safe.
    if (routerFlushRequested.exchange(false) && router.anyActive())
        router.allNotesOff(active);

    // Transport-aware hang prevention: stop -> flush. Also refresh the host tempo
    // for the analog LFO's Sync mode (falls back to the last-seen BPM if absent).
    if (auto* ph = getPlayHead())
        if (auto pos = ph->getPosition())
        {
            const bool playing = pos->getIsPlaying();
            router.updateTransport(playing, *active);
            if (auto bpm = pos->getBpm(); bpm && *bpm > 0.0) curBpm = *bpm;
            wasPlaying = playing;
        }

    // Apply any queued structural rebuild BEFORE anything else touches AMY. The rebuild
    // begins with RESET_SYNTHS (it tears synth 1 down, then redefines it), so a note-on
    // routed before it lands would target a momentarily-undefined synth — AMY then
    // accesses unallocated voice state (out-of-bounds). Applying it first also means the
    // live param deltas below stream on top of the fresh graph, not a stale one.
    active->flushPending();

    // Keep the pitch-bend range current, then translate incoming MIDI into backend
    // note/CC events (deterministic offs) — now targeting the freshly-rebuilt synth.
    if (pBendRange != nullptr) router.setPitchBendRangeSemitones(pBendRange->load());
    if (pVoiceMode != nullptr) router.setVoiceMode((int) std::lround(pVoiceMode->load()));
    // DX7 Transpose = a keyboard transpose (FM only); shifts the AMY note, so fixed ops
    // stay put and ratio ops move. 0 for the other engines.
    router.setNoteTranspose(engineIsFM() && pFmTranspose ? (int) std::lround(pFmTranspose->load()) : 0);
    // Capture this block's note-on(s) before routing consumes the buffer: FM uses the
    // velocity (DX7 KVS → per-operator level in streamFmParams); the analog LFO's Key
    // mode uses the note-on edge to retrigger the LFO phase in streamAnalogParams.
    analogNoteOn = false;
    {
        const bool fm = engineIsFM(), an = engineIsAnalog();
        if (fm || an)
            for (const auto meta : midi)
            {
                const auto msg = meta.getMessage();
                if (! msg.isNoteOn()) continue;
                if (fm) fmNoteVel.store(msg.getFloatVelocity(), std::memory_order_relaxed);
                if (an) analogNoteOn = true;
            }
    }
    router.process(midi, *active);

    // Stream any changed automatable macros to AMY (RT-safe, no allocation).
    streamMacrosToBackend();

    // Render (Software) or emit silence (Hardware).
    active->processBlock(buffer);

    // Master output DSP — bitcrusher (retro grit) -> WDF diode saturator (analog
    // warmth). The saturator's Drive (THD) carries its own gain compensation, so
    // level stays steady. Software only (Hardware mode's buffer is silence; the
    // board colours its own output).
    if (activeKind == IAmyBackend::Kind::Software && buffer.getNumChannels() > 0)
    {
        // EQ first: it shapes what the crusher and the diode are fed, which is where a
        // master EQ earns its place. Off = all three bands at 0 dB, which ShelfPeakEq skips
        // outright, so "off" is bit-identical to no EQ rather than an approximation of it.
        const bool eqOn = pEqOn == nullptr || pEqOn->load(std::memory_order_relaxed) >= 0.5f;
        eq.setGainsDb(eqOn && pEqLow  ? pEqLow ->load(std::memory_order_relaxed) : 0.0f,
                      eqOn && pEqMid  ? pEqMid ->load(std::memory_order_relaxed) : 0.0f,
                      eqOn && pEqHigh ? pEqHigh->load(std::memory_order_relaxed) : 0.0f);
        const bool crushOn = pCrushOn == nullptr || pCrushOn->load(std::memory_order_relaxed) >= 0.5f;
        const bool clipOn  = pClipOn  == nullptr || pClipOn->load(std::memory_order_relaxed)  >= 0.5f;
        if (pBcFreq)    crush.setFreqHz(pBcFreq->load(std::memory_order_relaxed));
        if (pBcBits)    crush.setBits(pBcBits->load(std::memory_order_relaxed));
        // Clipper OFF = drive 0, not a true bypass: the diode stage doubles as the 0 dBFS
        // safety ceiling, and switching an effect off must not remove the limiter.
        if (pClipDrive) clip.setDriveDb(clipOn ? pClipDrive->load(std::memory_order_relaxed) : 0.0f);
        float* chans[2] = { buffer.getWritePointer(0),
                            buffer.getNumChannels() > 1 ? buffer.getWritePointer(1) : nullptr };
        eq.process(chans, buffer.getNumChannels(), buffer.getNumSamples());
        if (crushOn) crush.process(chans, buffer.getNumChannels(), buffer.getNumSamples());   // true bypass
        clip.process(chans, buffer.getNumChannels(), buffer.getNumSamples());

        // Final output gain — the true end of the chain. Ramped per block so
        // automation doesn't zipper.
        const float target = pOutputGain ? juce::Decibels::decibelsToGain(pOutputGain->load(std::memory_order_relaxed)) : 1.0f;
        buffer.applyGainRamp(0, buffer.getNumSamples(), outGainCurrent, target);
        outGainCurrent = target;
    }

    // Hardware mode: if routing through the host MIDI-out, merge queued messages.
    if (activeKind == IAmyBackend::Kind::Hardware)
        if (auto* hw = dynamic_cast<HardwareBackend*>(active))
            hw->collectHostMidi(midi, buffer.getNumSamples());
        else
            midi.clear();
    else
        midi.clear(); // don't pass notes through in Software mode
}

HardwareBackend* AmyPlugProcessor::hardwareBackend()
{
    return dynamic_cast<HardwareBackend*>(hardware.get());
}

void AmyPlugProcessor::requestPanic()
{
    panicRequested.store(true);   // handled next processBlock (Software path)
    // In Hardware mode processBlock may not be running (transport stopped), so also
    // flush the board directly from here (the button/message thread). enqueue is
    // thread-safe; the sender thread delivers the all-notes-off/all-sound-off.
    if (activeKind == IAmyBackend::Kind::Hardware)
        if (auto* hw = hardwareBackend()) hw->allNotesOff();
}

void AmyPlugProcessor::sendPatchToHardware()
{
    std::lock_guard<std::recursive_mutex> lk(modelMutex);
    syncModelFromParams();                              // capture live params
    if (auto* hw = hardwareBackend()) hw->rebuildFrom(model);
}

void AmyPlugProcessor::setMode(IAmyBackend::Kind mode)
{
    // MUST run on the message thread (it may amy_start/amy_stop, which allocate).
    // handleAsyncUpdate/prepareToPlay call it there. suspendProcessing() fences the
    // audio callback so we never release the software engine mid-render.
    if (mode == activeKind) return;
    router.allNotesOff(active);                 // never leave a hung note across modes
    suspendProcessing(true);
    if (mode == IAmyBackend::Kind::Hardware)
    {
        active = hardware.get();
        activeKind = mode;
        software->release();                    // drop the shared global AMY engine
        engineown::releaseSoftware(this);       // ...and free it for other instances
        wasSoftwareOwner = false;
        // NB: do NOT claim the board here. Ownership is tied to an actual serial connection
        // (applyHardwareConnection), so a Hardware-mode instance that isn't connected never
        // owns the board — that's what stops a disconnected/software instance blocking it.
    }
    else
    {
        engineown::releaseHardware(this);       // leaving Hardware -> free the board
        software->prepare(lastSampleRate, lastBlockSize);   // re-acquire the engine
        engineown::claimSoftwareIfFree(this);               // grab the global token if free
        active = software.get();
        activeKind = mode;
    }
    applyHardwareConnection();                   // open the board (Hardware+owned) or close it
    suspendProcessing(false);
    rebuildEngineFromModel();                   // bring the new backend up to date
}

// Open the board's MIDI/serial ONLY when this instance is in Hardware mode AND owns the
// board; otherwise close them. This is the single gate for touching the physical board, so
// a Software-mode or non-owner instance can never hijack the port (the recall bug) and two
// Hardware instances can't both drive it (the "bitcrush" stacking). Message thread only.
void AmyPlugProcessor::applyHardwareConnection()
{
    auto* hw = hardwareBackend();
    if (hw == nullptr) return;

    // Do we WANT to drive the board? Only in Hardware mode with a serial port to open.
    const bool want = (activeKind == IAmyBackend::Kind::Hardware) && desiredHwSerial.isNotEmpty();

    // Ownership == holding the board's serial connection. Claim the token, then make the
    // connection real; if the serial can't be opened (another instance/process has it, or
    // it's gone) we do NOT own the board and give the token back. A Software-mode instance
    // (want=false) always lands in the else branch, so it can never own or block the board.
    if (want && engineown::claimHardwareIfFree(this))
    {
        if (! hw->serialConnected())
        {
            if (! hw->openSerial(desiredHwSerial)) { engineown::releaseHardware(this); return; }
            if (desiredHwMidi.isNotEmpty()) hw->openOutput(desiredHwMidi);
            // (the caller — setMode / handleAsyncUpdate — rebuilds right after, pushing the patch)
        }
    }
    else
    {
        hw->closeOutput();
        hw->closeSerial();
        engineown::releaseHardware(this);   // not driving -> free the board for another instance
    }
}

void AmyPlugProcessor::setDesiredHardwarePorts(const juce::String& midi, const juce::String& serial)
{
    desiredHwMidi = midi; desiredHwSerial = serial;
    applyHardwareConnection();   // acts now if we're already the Hardware owner; else just stored
}

bool AmyPlugProcessor::ownsHardwareBoard() const { return engineown::ownsHardware(this); }

bool AmyPlugProcessor::hardwareBoardHeldByOther() const { return engineown::hardwareOwnedByOther(this); }

bool AmyPlugProcessor::ownsSoftwareEngine() const
{
    return engineown::ownsSoftware(this);
}

void AmyPlugProcessor::takeOverSoftwareEngine()
{
    // User pressed "Use Engine Here": seize the global engine from whoever holds it,
    // then rebuild AMY from this instance's model (the previous owner falls silent on
    // its next block). Message thread — the rebuild is dispatched async.
    if (activeKind != IAmyBackend::Kind::Software) return;
    engineown::forceClaimSoftware(this);
    triggerAsyncUpdate();
}

void AmyPlugProcessor::rebuildEngineFromModel()
{
    // Off audio-thread. Sync APVTS -> model, then project the model onto the backend.
    std::lock_guard<std::recursive_mutex> lk(modelMutex);
    syncModelFromParams();
    // The rebuild resets AMY's voices; ask the audio thread to flush the note tracker
    // to match (avoids phantom held notes across a switch).
    routerFlushRequested.store(true);
    // A non-owning Software instance renders silence and never drains its wire FIFO,
    // so pushing a rebuild here would only accumulate and eventually overflow the FIFO
    // (dropping messages) — corrupting the patch it finally takes over with. Skip it;
    // the take-over path does one clean rebuild once this instance owns the engine.
    if (activeKind == IAmyBackend::Kind::Software && ! engineown::ownsSoftware(this))
        return;
    // Record the graph this rebuild will produce BEFORE queueing it. The audio thread
    // only trusts this once the backend reports the rebuild applied (graphSettled), so
    // publishing early is safe and publishing late would reopen the window.
    builtGraph.store(graphId((int) model.synths[0].engine,
                             (int) model.unisonVoices), std::memory_order_relaxed);
    if (active) active->rebuildFrom(model);
}

void AmyPlugProcessor::syncModelFromParams()
{
    std::lock_guard<std::recursive_mutex> lk(modelMutex);
    if (model.synths.empty()) model.synths.push_back({});
    auto& s = model.synths[0];                       // M2: single synth (channel 1)
    if (auto* p = state.getRawParameterValue(params::id::patchA))    s.patchNumber = (int) p->load();
    if (auto* p = state.getRawParameterValue(params::id::numVoices)) s.numVoices   = (int) p->load();
    // Mono/Legato are monophonic: rebuild the synth to a single voice so AMY steals
    // it on every new note (otherwise a held + new note would both sound).
    if (pVoiceMode && (int) std::lround(pVoiceMode->load()) != 0) s.numVoices = 1;
    if (mCutoff.ptr)  s.filterCutoff   = mCutoff.ptr->load();
    if (mReso.ptr)    s.filterReso     = mReso.ptr->load();
    if (mAttack.ptr)  s.ampAttack      = mAttack.ptr->load();
    if (mDecay.ptr)   s.ampDecay       = mDecay.ptr->load();
    if (mSustain.ptr) s.ampSustain     = mSustain.ptr->load();
    if (mRelease.ptr) s.ampRelease     = mRelease.ptr->load();
    if (mVolume.ptr)  model.masterVolume = mVolume.ptr->load();
    if (mReverb.ptr)  model.reverb     = mReverb.ptr->load();
    if (mChorus.ptr)  model.chorus     = mChorus.ptr->load();
    if (mEcho.ptr)    model.echo       = mEcho.ptr->load();

    // Engine + analog (Juno) params. filterCutoff/reso and the amp ADSR above are
    // reused as VCF freq/reso and the amp envelope, so mirror them into AnalogParams.
    s.engine = engineIsFM()     ? PatchModel::Engine::FM
             : engineIsAnalog() ? PatchModel::Engine::Analog
                                : PatchModel::Engine::FactoryPreset;
    auto& a = s.analog;
    auto rd = [this] (const char* id, float def) {
        if (auto* p = state.getRawParameterValue(id)) return p->load(); return def; };
    a.aWave = (int) rd(params::id::oscAWave, 3);  a.bWave = (int) rd(params::id::oscBWave, 1);
    a.cWave = (int) rd(params::id::oscCWave, 3);  a.dWave = (int) rd(params::id::oscDWave, 3);
    a.aFreq = rd(params::id::oscAFreq, 440.0f);  a.bFreq = rd(params::id::oscBFreq, 440.0f);
    a.cFreq = rd(params::id::oscCFreq, 440.0f);  a.dFreq = rd(params::id::oscDFreq, 440.0f);
    a.aCoarse = (int) rd(params::id::oscACoarse, 0); a.bCoarse = (int) rd(params::id::oscBCoarse, 0);
    a.cCoarse = (int) rd(params::id::oscCCoarse, 0); a.dCoarse = (int) rd(params::id::oscDCoarse, 0);
    a.aFine   = (int) rd(params::id::oscAFine, 0);   a.bFine   = (int) rd(params::id::oscBFine, 0);
    a.cFine   = (int) rd(params::id::oscCFine, 0);   a.dFine   = (int) rd(params::id::oscDFine, 0);
    a.vcfFreq = s.filterCutoff; a.vcfReso = s.filterReso;     // reused params
    a.aDuty = rd(params::id::oscADuty, 0.5f);  a.bDuty = rd(params::id::oscBDuty, 0.5f);
    a.cDuty = rd(params::id::oscCDuty, 0.5f);  a.dDuty = rd(params::id::oscDDuty, 0.5f);
    a.aLevel = rd(params::id::oscALevel, 0.7f); a.bLevel = rd(params::id::oscBLevel, 0.5f);
    a.cLevel = rd(params::id::oscCLevel, 0.0f); a.dLevel = rd(params::id::oscDLevel, 0.0f);
    a.lfoWave = (int) rd(params::id::lfoWave, 4); a.lfoFreq = rd(params::id::lfoFreq, 4.0f);
    a.lfoToPitch = rd(params::id::lfoToPitch, 0.0f); a.lfoToPwm = rd(params::id::lfoToPwm, 0.0f);
    a.lfoToFilter = rd(params::id::lfoToFilter, 0.0f);
    a.lfoMode = (int) rd(params::id::lfoMode, (float) analoglfo::Poly);
    a.lfoSyncRate = (int) rd(params::id::lfoSyncRate, (float) analoglfo::defaultRateIndex());
    a.filterType = (int) rd(params::id::vcfType, 1);
    a.vcfKbd = rd(params::id::vcfKbd, 0.0f); a.vcfEnv = rd(params::id::vcfEnv, 0.0f);
    a.vcfA = rd(params::id::vcfAttack, 0.0f); a.vcfD = rd(params::id::vcfDecay, 0.6f);
    a.vcfS = rd(params::id::vcfSustain, 0.3f); a.vcfR = rd(params::id::vcfRelease, 0.4f);
    a.ampA = s.ampAttack; a.ampD = s.ampDecay; a.ampS = s.ampSustain; a.ampR = s.ampRelease;
    if (mEqLow.ptr)  model.eqLow  = mEqLow.ptr->load();
    if (mEqMid.ptr)  model.eqMid  = mEqMid.ptr->load();
    if (mEqHigh.ptr) model.eqHigh = mEqHigh.ptr->load();
    auto onOf = [] (std::atomic<float>* p) { return p == nullptr || p->load() >= 0.5f; };
    model.reverbOn = onOf(pReverbOn); model.chorusOn = onOf(pChorusOn); model.echoOn = onOf(pEchoOn);
    model.eqOn     = onOf(pEqOn);     model.crushOn  = onOf(pCrushOn);  model.clipOn = onOf(pClipOn);
    model.reverbSize    = rd(params::id::reverbSize,    0.85f);
    model.reverbDamping = rd(params::id::reverbDamping, 0.5f);
    model.chorusRate    = rd(params::id::chorusRate,    0.5f);
    model.chorusDepth   = rd(params::id::chorusDepth,   0.5f);
    model.echoTime      = rd(params::id::echoTime,      500.0f);
    model.echoFeedback  = rd(params::id::echoFeedback,  0.0f);
    model.echoTone      = rd(params::id::echoTone,      0.0f);
    model.clipDrive     = rd(params::id::clipDrive,     0.0f);
    model.bcFreq        = rd(params::id::bcFreq,        48000.0f);
    model.bcBits        = rd(params::id::bcBits,        16.0f);
    model.outputGain    = rd(params::id::outputGain,    0.0f);
    model.glide         = rd(params::id::glide,         0.0f);
    model.voiceMode     = (int) rd(params::id::voiceMode,    0.0f);
    model.unisonVoices  = (int) rd(params::id::unisonVoices, 1.0f);
    model.unisonDetune  = rd(params::id::unisonDetune,  12.0f);

    // FM (DX7) engine params. The master amp envelope reuses s.ampAttack..ampRelease.
    auto& fm = s.fm;
    if (pAlgorithm)      fm.algorithm = (int) std::lround(pAlgorithm->load()) + 1;   // choice index 0..31 -> algo 1..32
    if (mFmFeedback.ptr) fm.feedback  = mFmFeedback.ptr->load();
    for (int e = 0; e < 4; ++e)
    {
        if (mFmPitchRate[e].ptr)  fm.pitchEgRate[e]  = mFmPitchRate[e].ptr->load();
        if (mFmPitchLevel[e].ptr) fm.pitchEgLevel[e] = mFmPitchLevel[e].ptr->load();
    }
    if (pFmLfoSpeed) fm.lfoSpeed = pFmLfoSpeed->load();
    if (pFmLfoWave)  fm.lfoWave  = (int) std::lround(pFmLfoWave->load());   // choice index 0..5
    if (pFmLfoPmd)   fm.lfoPmd   = pFmLfoPmd->load();
    if (pFmLfoAmd)   fm.lfoAmd   = pFmLfoAmd->load();
    if (pFmLfoPms)   fm.lfoPms   = (int) std::lround(pFmLfoPms->load());
    if (pFmTranspose) fm.transpose = (int) std::lround(pFmTranspose->load());
    for (int i = 0; i < PatchModel::kFmOps; ++i)
    {
        auto& op = fm.ops[i];
        if (pFmCoarse[i])      op.coarse      = (int) std::lround(pFmCoarse[i]->load());
        if (pFmFine[i])        op.fine        = (int) std::lround(pFmFine[i]->load());
        if (pFmDetune[i])      op.detune      = (int) std::lround(pFmDetune[i]->load());
        if (mFmOutLevel[i].ptr) op.outputLevel = (int) std::lround(mFmOutLevel[i].ptr->load());
        for (int e = 0; e < 4; ++e)
        {
            if (mFmEgRate[i][e].ptr)  op.egRate[e]  = mFmEgRate[i][e].ptr->load();
            if (mFmEgLevel[i][e].ptr) op.egLevel[e] = mFmEgLevel[i][e].ptr->load();
        }
        if (pFmFixed[i])     op.fixedFreq = pFmFixed[i]->load() > 0.5f;
        if (pFmAms[i])       op.ampModSens = (int) std::lround(pFmAms[i]->load());  // choice 0..3
        if (pFmVel[i])       op.velSens    = (int) std::lround(pFmVel[i]->load());  // 0..7
    }
}

int AmyPlugProcessor::liveGraphId() const
{
    const int engine  = pEngine ? (int) std::lround(pEngine->load(std::memory_order_relaxed)) : 0;
    const int unison  = pUnisonVoices
                      ? (int) std::lround(pUnisonVoices->load(std::memory_order_relaxed)) : 1;
    return graphId(engine, unison);
}

void AmyPlugProcessor::streamMacrosToBackend()
{
    if (active == nullptr) return;
    if (engineIsAnalog() || engineIsFM())
    {
        // Per-oscillator streaming only once AMY is running the graph the parameters
        // describe. Both halves matter: `graphSettled` covers a rebuild that is queued
        // but not yet applied, and the id comparison covers a parameter that changed
        // without producing a rebuild at all. Returning early leaves every Macro::last
        // untouched, so nothing is lost — the change streams on the first block after
        // the graph catches up.
        if (! active->graphSettled()) return;
        if (builtGraph.load(std::memory_order_relaxed) != liveGraphId()) return;
    }
    if (engineIsAnalog()) { streamAnalogParams(); return; }
    if (engineIsFM())     { streamFmParams();     return; }
    constexpr int ch = kMacroSynth;

    auto stream = [this] (Macro& m, auto build)
    {
        if (m.ptr == nullptr) return;
        const float v = m.ptr->load(std::memory_order_relaxed);
        if (v != m.last)
        {
            m.last = v;
            WireBuilder w; build(w, v);
            active->streamWire(w.str(), w.size());
        }
    };

    stream(mCutoff, [] (WireBuilder& w, float v) { w.synth(ch).filterFreq(v); });
    stream(mReso,   [] (WireBuilder& w, float v) { w.synth(ch).resonance(v); });
    streamGlobalFx();   // master volume + reverb/chorus/echo/EQ

    // Amp ADSR -> one bp0 breakpoint message, rebuilt if any of the four changed.
    if (mAttack.ptr && mDecay.ptr && mSustain.ptr && mRelease.ptr)
    {
        const float a = mAttack.ptr->load(std::memory_order_relaxed);
        const float d = mDecay.ptr->load(std::memory_order_relaxed);
        const float s = mSustain.ptr->load(std::memory_order_relaxed);
        const float r = mRelease.ptr->load(std::memory_order_relaxed);
        if (a != mAttack.last || d != mDecay.last || s != mSustain.last || r != mRelease.last)
        {
            mAttack.last = a; mDecay.last = d; mSustain.last = s; mRelease.last = r;
            // bp0 is the amp envelope only on Juno (0..127); on DX7 etc. it drives
            // the carrier's pitch, so don't override it there (record the change but
            // don't send). Mirrors PatchModel::ampEnvIsBp0.
            const int curPatch = pPatch ? (int) std::lround(pPatch->load(std::memory_order_relaxed)) : 0;
            if (curPatch >= 0 && curPatch <= 127)
            {
                char bp[48];
                std::snprintf(bp, sizeof bp, "%d,1,%d,%.3f,%d,0",
                              (int) std::lround(a * 1000.0f), (int) std::lround(d * 1000.0f),
                              (double) s, (int) std::lround(r * 1000.0f));
                WireBuilder w; w.synth(ch).bp0(bp);
                active->streamWire(w.str(), w.size());
            }
        }
    }
}

void AmyPlugProcessor::streamAnalogParams()
{
    // Audio thread, RT-safe (snprintf into stack buffers). Waves/filter-type/engine
    // are structural (rebuild); everything here streams osc-level coef updates that
    // AMY applies per-index without retriggering. Synth 1 (kMacroSynth) for M3b.
    auto one = [this] (Macro& m, const char* fmt)
    {
        if (m.ptr == nullptr) return;
        const float v = m.ptr->load(std::memory_order_relaxed);
        if (v != m.last) { m.last = v; char b[64]; std::snprintf(b, sizeof b, fmt, (double) v);
                           active->streamWire(b, (int) std::strlen(b)); }
    };

    // VCF (osc 0): freq=idx0, reso, kbd=idx1, env=idx4, lfo->filter=idx5.
    one(mCutoff,    "i1v0F%g");
    one(mReso,      "i1v0R%g");
    one(mVcfKbd,    "i1v0F,%g");
    one(mVcfEnv,    "i1v0F,,,,%g");
    one(mLfoFilter, "i1v0F,,,,,%g");
    // Unison stacks U detuned copies of the OSC A+B pair (emitAnalog): OSC A copies
    // live on oscs 2,4,6,…, OSC B on 3,5,7,…. EVERY per-osc edit must reach ALL
    // copies, or a changed level/env/tune only lands on copy 0 and the rest keep
    // their stale (rebuild-time) values — which reads as "the amp env doesn't apply
    // and the note hangs until a rebuild".
    const int   U   = pUnisonVoices ? juce::jlimit(1, 4, (int) std::lround(pUnisonVoices->load())) : 1;
    const float det = mUnisonDetune.ptr ? mUnisonDetune.ptr->load(std::memory_order_relaxed) : 0.0f;
    const bool  detuneChanged = mUnisonDetune.ptr && det != mUnisonDetune.last;
    auto offCents = [] (int k, int u, float d) { return u <= 1 ? 0.0f : -d + 2.0f * d * (float) k / (float) (u - 1); };
    // Four base oscs A/B/C/D per unison copy: osc = 2 + copy*4 + which (0=A..3=D).
    auto oscFor = [] (int which, int k) { return 2 + k * 4 + which; };

    // ---- LFO mode (Poly / Free / Key / Sync) --------------------------------
    // AMY's LFO (osc1) is per-voice and free-running. We synthesise the modes by
    // choosing WHEN to phase-reset (P0, which broadcasts to every voice and warps
    // the live phase — so it both aligns and retriggers) and, in Sync, WHAT freq to
    // stream. See AnalogLfo.h.
    const int  lfoMode  = pLfoMode     ? juce::jlimit(0, 3, (int) std::lround(pLfoMode->load()))
                                       : analoglfo::Poly;
    const int  syncRate = pLfoSyncRate ? (int) std::lround(pLfoSyncRate->load())
                                       : analoglfo::defaultRateIndex();
    const bool resync   = lfoResyncPending.exchange(false, std::memory_order_relaxed)
                          || lfoMode != lastLfoMode || syncRate != lastSyncRate;
    lastLfoMode = lfoMode; lastSyncRate = syncRate;

    auto lfoP0 = [this] { const char* p = "i1v1P0"; active->streamWire(p, 6); };

    if (lfoMode == analoglfo::Free || lfoMode == analoglfo::Sync)
    {   if (resync) lfoP0(); }                     // one global LFO: align all voices
    else if (lfoMode == analoglfo::Key)
    {   if (analogNoteOn) lfoP0(); }               // restart the LFO on every note-on
    // Poly: never reset — each voice's LFO free-runs (the pre-M5 behaviour).

    // LFO osc1 freq (mod depths onto every copy's pitch/PWM handled below).
    if (lfoMode == analoglfo::Sync)
    {
        const double hz = analoglfo::syncHz(syncRate, curBpm);
        if (resync || hz != lastSyncHz)
        {
            lastSyncHz = hz;
            // ",0,,,,,0" = const, note 0, ..., BEND 0. Fully specify the LFO's freq coefs
            // rather than relying on the build-time message having zeroed the bend one.
            char b[48]; std::snprintf(b, sizeof b, "i1v1f%g,0,,,,,0", hz);
            active->streamWire(b, (int) std::strlen(b));
        }
        mLfoFreq.last = std::nanf("");             // leaving Sync re-asserts the manual freq
    }
    else
    {
        one(mLfoFreq, "i1v1f%g,0,,,,,0");          // manual freq (Poly / Free / Key); bend 0
        lastSyncHz = -1.0;
    }
    auto lfoDepth = [&] (Macro& m, char letter)   // letter 'f' (pitch) or 'd' (pwm)
    {
        if (m.ptr == nullptr) return;
        const float v = m.ptr->load(std::memory_order_relaxed);
        if (v == m.last) return;
        m.last = v;
        for (int k = 0; k < U; ++k) for (int w = 0; w < 4; ++w)
        { char b[48]; std::snprintf(b, sizeof b, "i1v%d%c,,,,,%g", oscFor(w, k), letter, (double) v);
          active->streamWire(b, (int) std::strlen(b)); }
    };
    lfoDepth(mLfoPitch, 'f');
    lfoDepth(mLfoPwm,   'd');

    // OSC A/B/C/D pitch: base Freq * 2^((coarse + fine/100)/12), then the per-copy
    // unison detune. Re-send all copies if Freq/Coarse/Fine OR the unison detune changed.
    auto pitch = [&] (Macro& f, Macro& c, Macro& n, int which)
    {
        if (! (f.ptr && c.ptr && n.ptr)) return;
        const float fv=f.ptr->load(), cv=c.ptr->load(), nv=n.ptr->load();
        if (! (fv!=f.last || cv!=c.last || nv!=n.last || detuneChanged)) return;
        f.last=fv; c.last=cv; n.last=nv;
        const float base = fv * std::pow(2.0f, (cv + nv / 100.0f) / 12.0f);
        for (int k = 0; k < U; ++k)
        {
            const float hz = base * std::pow(2.0f, offCents(k, U, det) / 1200.0f);
            char b[48]; std::snprintf(b, sizeof b, "i1v%df%g", oscFor(which, k), (double) hz);
            active->streamWire(b, (int) std::strlen(b));
        }
    };
    pitch(mOscAFreq, mOscACoarse, mOscAFine, 0);
    pitch(mOscBFreq, mOscBCoarse, mOscBFine, 1);
    pitch(mOscCFreq, mOscCCoarse, mOscCFine, 2);
    pitch(mOscDFreq, mOscDCoarse, mOscDFine, 3);
    if (mUnisonDetune.ptr) mUnisonDetune.last = det;   // consume after all pitch() calls

    // OSC duty / level to every copy. Level writes const AND eg0 (a<L>,0,0,<L>,0,0)
    // so the amp env keeps shaping it (must match emitAnalog).
    auto perCopy = [&] (Macro& m, int which, const char* fmt, bool twice)
    {
        if (m.ptr == nullptr) return;
        const float v = m.ptr->load(std::memory_order_relaxed);
        if (v == m.last) return;
        m.last = v;
        for (int k = 0; k < U; ++k)
        {
            char b[64];
            if (twice) std::snprintf(b, sizeof b, fmt, oscFor(which, k), (double) v, (double) v);
            else       std::snprintf(b, sizeof b, fmt, oscFor(which, k), (double) v);
            active->streamWire(b, (int) std::strlen(b));
        }
    };
    perCopy(mOscADuty,  0, "i1v%dd%g", false);
    perCopy(mOscBDuty,  1, "i1v%dd%g", false);
    perCopy(mOscCDuty,  2, "i1v%dd%g", false);
    perCopy(mOscDDuty,  3, "i1v%dd%g", false);
    perCopy(mOscALevel, 0, "i1v%da%g,0,0,%g,0,0", true);
    perCopy(mOscBLevel, 1, "i1v%da%g,0,0,%g,0,0", true);
    perCopy(mOscCLevel, 2, "i1v%da%g,0,0,%g,0,0", true);
    perCopy(mOscDLevel, 3, "i1v%da%g,0,0,%g,0,0", true);

    // Amp env (bp0 'A') to every audio osc; filter env (bp1 'B') to osc 0.
    auto env = [this] (std::initializer_list<int> oscs, char letter,
                       Macro& a, Macro& d, Macro& s, Macro& r)
    {
        if (! (a.ptr && d.ptr && s.ptr && r.ptr)) return;
        const float av=a.ptr->load(), dv=d.ptr->load(), sv=s.ptr->load(), rv=r.ptr->load();
        if (av!=a.last || dv!=d.last || sv!=s.last || rv!=r.last)
        {
            a.last=av; d.last=dv; s.last=sv; r.last=rv;
            for (int osc : oscs)
            {
                char b[80]; std::snprintf(b, sizeof b, "i1v%d%c%d,1,%d,%.3f,%d,0", osc, letter,
                    (int) std::lround(av*1000.0f), (int) std::lround(dv*1000.0f), (double) sv,
                    (int) std::lround(rv*1000.0f));
                active->streamWire(b, (int) std::strlen(b));
            }
        }
    };
    // Amp env -> every audio osc (2 .. 2U+1).
    if (mAttack.ptr && mDecay.ptr && mSustain.ptr && mRelease.ptr)
    {
        const float av=mAttack.ptr->load(), dv=mDecay.ptr->load(), sv=mSustain.ptr->load(), rv=mRelease.ptr->load();
        if (av!=mAttack.last || dv!=mDecay.last || sv!=mSustain.last || rv!=mRelease.last)
        {
            mAttack.last=av; mDecay.last=dv; mSustain.last=sv; mRelease.last=rv;
            for (int osc = 2; osc < 2 + 4 * U; ++osc)
            {
                char b[80]; std::snprintf(b, sizeof b, "i1v%dA%d,1,%d,%.3f,%d,0", osc,
                    (int) std::lround(av*1000.0f), (int) std::lround(dv*1000.0f), (double) sv,
                    (int) std::lround(rv*1000.0f));
                active->streamWire(b, (int) std::strlen(b));
            }
        }
    }
    env({ 0 }, 'B', mVcfA, mVcfD, mVcfS, mVcfR);      // filter env -> osc 0

    streamGlobalFx();   // master volume + reverb/chorus/echo/EQ
}

void AmyPlugProcessor::streamFmParams()
{
    // Audio thread, RT-safe. The FM (DX7) voice: osc 0 is the ALGO controller, osc 1
    // is the LFO, oscs 2..7 are operators. The algorithm (o) and the whole LFO wiring
    // are structural (rebuild); feedback, per-op ratio/level/envelope and the pitch EG
    // stream as coef updates.
    auto one = [this] (Macro& m, const char* fmt)
    {
        if (m.ptr == nullptr) return;
        const float v = m.ptr->load(std::memory_order_relaxed);
        if (v != m.last) { m.last = v; char b[64]; std::snprintf(b, sizeof b, fmt, (double) v);
                           active->streamWire(b, (int) std::strlen(b)); }
    };

    // Re-send an operator's amp envelope (bp0 'A') if any of its DX7 4R/4L values
    // changed. The full EG is rendered to AMY's exact breakpoint form (Dx7Envelope) —
    // the C variant is allocation-free, so this is RT-safe.
    auto env = [this] (int osc, int i)
    {
        float rate[4], level[4]; bool changed = false;
        for (int e = 0; e < 4; ++e)
        {
            rate[e]  = mFmEgRate[i][e].ptr  ? mFmEgRate[i][e].ptr->load(std::memory_order_relaxed)  : 99.0f;
            level[e] = mFmEgLevel[i][e].ptr ? mFmEgLevel[i][e].ptr->load(std::memory_order_relaxed) : 0.0f;
            if (mFmEgRate[i][e].ptr  && rate[e]  != mFmEgRate[i][e].last)  changed = true;
            if (mFmEgLevel[i][e].ptr && level[e] != mFmEgLevel[i][e].last) changed = true;
        }
        if (! changed) return;
        for (int e = 0; e < 4; ++e) { mFmEgRate[i][e].last = rate[e]; mFmEgLevel[i][e].last = level[e]; }
        char b[160]; int n = std::snprintf(b, sizeof b, "i1v%dA", osc);
        n += dx7env::egToBreakpointsC(b + n, (int) sizeof b - n, rate, level);
        active->streamWire(b, n);
    };

    // The LFO tremolo depth reaching operator i (amp mod-coef, index 5). The LFO is
    // structural, so this is constant between rebuilds; it must be re-sent whenever the
    // operator level streams, else the level update would wipe the amp-coef.
    const float lfoAmd = pFmLfoAmd ? pFmLfoAmd->load(std::memory_order_relaxed) : 0.0f;
    auto tremForOp = [this, lfoAmd] (int i) -> float
    {
        const bool on = pFmAms[i] && pFmAms[i]->load(std::memory_order_relaxed) > 0.5f;
        return on ? (float) dx7lfo::ampLfoAmp(lfoAmd) : 0.0f;
    };

    one(mFmFeedback, "i1v0b%g");                       // ALGO osc self-feedback

    // Global pitch EG on the ALGO osc (v0 bp0 'A') — re-send if any 4R/4L value changed.
    {
        float pr[4], pl[4]; bool ch = false;
        for (int e = 0; e < 4; ++e)
        {
            pr[e] = mFmPitchRate[e].ptr  ? mFmPitchRate[e].ptr->load(std::memory_order_relaxed)  : 99.0f;
            pl[e] = mFmPitchLevel[e].ptr ? mFmPitchLevel[e].ptr->load(std::memory_order_relaxed) : 50.0f;
            if (mFmPitchRate[e].ptr  && pr[e] != mFmPitchRate[e].last)  ch = true;
            if (mFmPitchLevel[e].ptr && pl[e] != mFmPitchLevel[e].last) ch = true;
        }
        if (ch)
        {
            for (int e = 0; e < 4; ++e) { mFmPitchRate[e].last = pr[e]; mFmPitchLevel[e].last = pl[e]; }
            char b[160]; int n = std::snprintf(b, sizeof b, "i1v0A");
            n += dx7env::pitchEgToBreakpointsC(b + n, (int) sizeof b - n, pr, pl);
            active->streamWire(b, n);
        }
    }

    // Latest note-on velocity — the operator levels are scaled by it (DX7 KVS below).
    const float noteVel = fmNoteVel.load(std::memory_order_relaxed);

    for (int i = 0; i < PatchModel::kFmOps; ++i)
    {
        // ⚠️ Operator k goes on osc 7-k, NOT 2+k, and the algo list below is ascending —
        // both to match fm.py, which generated AMY's factory bank. We had the mirror image
        // (op1 on osc7, `O7,6,5,4,3,2`): topologically the same algorithm, which is why RMS
        // and the attack envelope matched, but AMY renders oscillators BY INDEX, so the
        // mirror put every modulator on the far side of its carrier in render order. Same
        // notes, smeared modulation — heard as phasiness and lost pluck after "To Editor".
        const int osc = 7 - i;   // operators live on oscs 2..7 (osc 1 is the LFO)
        // Coarse/Fine/Detune -> the operator frequency: a ratio (I) or, in fixed mode,
        // an absolute Hz (f<hz>,0). Streamed as a coef update on change (mode toggle
        // itself is structural). Derived via the DX7 math so values stay in AMY's range.
        {
            const int coarse = pFmCoarse[i] ? (int) std::lround(pFmCoarse[i]->load(std::memory_order_relaxed)) : 1;
            const int fine   = pFmFine[i]   ? (int) std::lround(pFmFine[i]->load(std::memory_order_relaxed))   : 0;
            const int detune = pFmDetune[i] ? (int) std::lround(pFmDetune[i]->load(std::memory_order_relaxed)) : 7;
            const bool fixed = pFmFixed[i] && pFmFixed[i]->load(std::memory_order_relaxed) > 0.5f;
            const float f = fixed ? (float) juce::jlimit(0.001, 20000.0, dx7osc::coarseFineFixedHz(coarse, fine, detune))
                                  : (float) dx7osc::coarseFineRatio(coarse, fine, detune);
            if (f != mFmFreqLast[i])
            {
                mFmFreqLast[i] = f;
                char b[48];
                if (fixed) std::snprintf(b, sizeof b, "i1v%df%g,0", osc, (double) f);
                else       std::snprintf(b, sizeof b, "i1v%dI%g",   osc, (double) f);
                active->streamWire(b, (int) std::strlen(b));
            }
        }
        // Amp coefs [const,note,vel,eg0,eg1,mod]: const = Output Level scaled by
        // velocity (DX7 KVS), vel = 0 (AMY never feeds velocity to operator oscs, so a
        // COEF_VEL there would zero the op), eg0 = 1 (env carries depth), mod = LFO
        // tremolo. Re-emit when Output Level, Vel Sens, OR the note-on velocity changes,
        // so playing harder scales the operator level -> carriers louder, modulators
        // brighter. velLevelScale(velSens 0) = 1.0, so default patches are unaffected.
        {
            const float lvl = mFmOutLevel[i].ptr ? mFmOutLevel[i].ptr->load(std::memory_order_relaxed) : 0.0f;
            const float vs  = pFmVel[i] ? pFmVel[i]->load(std::memory_order_relaxed) : 0.0f;
            if (mFmOutLevel[i].ptr && (lvl != mFmOutLevel[i].last || vs != mFmVelLast[i]
                                       || noteVel != mFmNoteVelLast))
            {
                mFmOutLevel[i].last = lvl; mFmVelLast[i] = vs;
                const double base = dx7osc::outputLevelToAmp((int) std::lround(lvl));
                const double amp  = base * dx7osc::velLevelScale(noteVel, (int) std::lround(vs));
                char b[80]; std::snprintf(b, sizeof b, "i1v%da%g,0,0,1,0,%g",
                                          osc, amp, (double) tremForOp(i));
                active->streamWire(b, (int) std::strlen(b));
            }
        }
        env(osc, i);   // per-op DX7 4R/4L envelope
    }
    mFmNoteVelLast = noteVel;   // one velocity drives all ops; update after the loop

    // No master amp env on the ALGO osc — the operator envelopes own the voice.
    streamGlobalFx();   // master volume + reverb/chorus/echo/EQ
}

void AmyPlugProcessor::streamGlobalFx()
{
    // Master volume + bus FX (reverb/chorus/echo) + 3-band EQ — global, shared by
    // every engine. Streamed RT-safe so the UI knobs are live in all modes.
    if (active == nullptr) return;
    auto one = [this] (Macro& m, const char* fmt)
    {
        if (m.ptr == nullptr) return;
        const float v = m.ptr->load(std::memory_order_relaxed);
        if (v != m.last) { m.last = v; char b[48]; std::snprintf(b, sizeof b, fmt, (double) v);
                           active->streamWire(b, (int) std::strlen(b)); }
    };
    one(mVolume, "V%g");
    // Glide (portamento) only bites in Mono/Legato: AMY glides a REUSED voice, so in
    // Poly (a fresh voice per note) it does nothing useful. Force 0 in Poly. It must
    // sit on the pitch-generating oscs: on the analog engine those are the AUDIO oscs
    // (2..), not the base osc0 (VCF); FM's base osc IS the note-follower (synth-level ok).
    if (mGlide.ptr != nullptr)
    {
        const bool glideOn = pVoiceMode && (int) std::lround(pVoiceMode->load(std::memory_order_relaxed)) != 0;
        const float g = glideOn ? mGlide.ptr->load(std::memory_order_relaxed) : 0.0f;
        if (g != mGlide.last)
        {
            mGlide.last = g;
            if (engineIsAnalog())
            {
                const int U = pUnisonVoices ? juce::jlimit(1, 4, (int) std::lround(pUnisonVoices->load(std::memory_order_relaxed))) : 1;
                for (int osc = 2; osc < 2 + 4 * U; ++osc)
                { char b[32]; std::snprintf(b, sizeof b, "i1v%dm%g", osc, (double) g);
                  active->streamWire(b, (int) std::strlen(b)); }
            }
            else
            { char b[32]; std::snprintf(b, sizeof b, "i1m%g", (double) g);
              active->streamWire(b, (int) std::strlen(b)); }
        }
    }

    // Each effect re-sends its full AMY parameter list when any of its params change.
    // Buffer-size params we don't expose are pinned to AMY's defaults.
    //
    // Each member is SMOOTHED toward its target (one-pole, ~25 ms) instead of
    // snapping: a fast Echo Time move re-lengths the delay line and a fast EQ move
    // recomputes the biquad coefficients, both of which crackle on an abrupt jump.
    // Gliding the streamed value spreads the change into small per-block steps. We
    // keep re-sending the whole list until every member has settled on its target.
    auto group = [this] (std::initializer_list<Macro*> ms, auto build)
    {
        bool moving = false;
        for (auto* m : ms)
        {
            if (m->ptr == nullptr) continue;
            const float target = m->target();                 // gated by the effect's switch
            if (std::isnan(m->last)) { m->last = target; moving = true; continue; } // first call: send once
            const float eps = 1.0e-5f * (1.0f + std::fabs(target));
            if (std::fabs(target - m->last) > eps)
            {
                m->last += (target - m->last) * fxSmoothCoef;
                if (std::fabs(target - m->last) <= eps) m->last = target;           // settle exactly
                moving = true;
            }
        }
        if (! moving) return;
        char b[80]; build(b);
        active->streamWire(b, (int) std::strlen(b));
    };
    group({ &mReverb, &mReverbSize, &mReverbDamp }, [this] (char* b) {
        std::snprintf(b, 80, "h%g,%g,%g,3000", (double) mReverb.last, (double) mReverbSize.last, (double) mReverbDamp.last); });
    group({ &mChorus, &mChorusRate, &mChorusDepth }, [this] (char* b) {
        std::snprintf(b, 80, "k%g,320,%g,%g", (double) mChorus.last, (double) mChorusRate.last, (double) mChorusDepth.last); });
    group({ &mEcho, &mEchoTime, &mEchoFb, &mEchoTone }, [this] (char* b) {
        std::snprintf(b, 80, "M%g,%g,743,%g,%g", (double) mEcho.last, (double) mEchoTime.last, (double) mEchoFb.last, (double) mEchoTone.last); });
    group({ &mEqLow, &mEqMid, &mEqHigh }, [this] (char* b) {
        std::snprintf(b, 80, "x%g,%g,%g", (double) mEqLow.last, (double) mEqMid.last, (double) mEqHigh.last); });
}

// A factory patch carries its own filter setting, amp envelope and effects in its wire.
// toWireMessages then broadcasts OUR macros on top of it — filterFreq, resonance and (for
// analog patches) bp0 — plus the global `h/k/M/x`. So selecting a preset used to play the
// patch with our defaults stamped over it: cutoff 8000, resonance 0.7, a 5 ms attack, no
// chorus and a flat EQ, whatever the patch actually said. Measured, patch 1's own attack is
// 518 ms and patch 20's is 582 ms — you were hearing neither.
//
// Adopting the patch's values into the parameters makes the macros we broadcast agree with
// the patch, so the preset sounds as it was voiced AND "To Editor" lands on the same sound
// instead of a different one. Runs once per selection, on the message thread.
void AmyPlugProcessor::adoptFactoryPatchSettings()
{
    if (auto* e = state.getRawParameterValue(params::id::engine);
        e == nullptr || (int) std::lround(e->load()) != 0) return;      // Factory engine only

    auto* pa = state.getRawParameterValue(params::id::patchA);
    const int patch = pa != nullptr ? (int) std::lround(pa->load()) : -1;
    if (patch == lastAdoptedPatch) return;                             // already done, or a knob moved
    lastAdoptedPatch = patch;
    if (patch < 0 || patch >= kBuiltinPatchCount) return;

    const juce::String wire { kBuiltinPatchCommands[patch] };
    auto setP = [this] (juce::StringRef id, float value)
    { if (auto* p = state.getParameter(id)) p->setValueNotifyingHost(p->convertTo0to1(value)); };

    // Effects the patch carries (`x` EQ, `k` chorus). Echo and reverb are left alone: they
    // read as the room you put a patch in, and the factory patches do not set them.
    //
    // ⚠️ Adoption must be TOTAL, not additive. A patch that does not name an effect has to
    // SILENCE it, not inherit whatever the previously selected patch left behind. This was
    // the release blocker: Juno patch 0 — where the plugin sits at startup — ends
    // `x0,0,0k1,,0.5,0.5Z`, i.e. CHORUS AT FULL LEVEL, and none of the DX7 patches name a
    // chorus at all. So every DX7 patch was played through Juno's chorus. A chorus is a
    // modulated delay: it smeared the attack from 0.63 ms to 4-9 ms and, because its LFO
    // free-runs, differently on every note — "the pluckiness comes and goes", "it phases
    // like crazy". Isolated in bare libamy (AMY's own patch 224 is flat 0.63 ms across 18
    // notes; adding only our `k1.0` line reproduces the smear): see
    // docs/investigation/ATTACK-DEGRADATION.md and tests/PluginNullTests.cpp "[emitcmp]".
    //
    // The apparent "degrades after N notes" was the FX smoothing ramp bringing the chorus
    // up to full, not voice reuse — which is why every rebuild (preset switch, voice-count
    // change) bought back a few punchy notes.
    {
        FactoryFx fx;
        const bool parsed = factoryFxFromWire(wire, fx);
        if (parsed && fx.hasEq)
        {
            setP(params::id::eqLow, fx.eqLow); setP(params::id::eqMid, fx.eqMid);
            setP(params::id::eqHigh, fx.eqHigh);
            setP(params::id::eqOn, 1.0f);
        }
        else                                       // patch names no EQ -> flat, not the last one's
        {
            setP(params::id::eqLow, 0.0f); setP(params::id::eqMid, 0.0f);
            setP(params::id::eqHigh, 0.0f);
        }

        if (parsed && fx.hasChorus)
        {
            setP(params::id::chorus, juce::jlimit(0.0f, 1.0f, fx.chorusLevel));
            setP(params::id::chorusRate, fx.chorusRate);
            setP(params::id::chorusDepth, fx.chorusDepth);
            setP(params::id::chorusOn, 1.0f);
        }
        else                                       // patch names no chorus -> silent
        {
            setP(params::id::chorus, 0.0f);
        }
    }

    // The macros we would otherwise stamp over an analog patch: its filter, and its amp
    // envelope. DX7 patches keep their own bp0 (it is the pitch envelope there, and
    // ampEnvIsBp0 already skips them), so only the analog ones need this.
    if (PatchModel::AnalogParams an; factoryAnalogWireToParams(wire, an))
    {
        setP(params::id::filterCutoff, an.vcfFreq);
        setP(params::id::filterReso,   an.vcfReso);
        setP(params::id::ampAttack,  an.ampA); setP(params::id::ampDecay,   an.ampD);
        setP(params::id::ampSustain, an.ampS); setP(params::id::ampRelease, an.ampR);
    }

    // Those writes went through the dirty watcher. Adopting a preset's own settings IS the
    // load, not an edit — so the patch is clean.
    presetDirty.store(false, std::memory_order_relaxed);
}

void AmyPlugProcessor::handleAsyncUpdate()
{
    adoptFactoryPatchSettings();   // before the rebuild, so it emits the adopted values
    // Message thread. Apply a pending Software/Hardware switch (setMode rebuilds), or
    // otherwise a structural change (patch/voices/engine).
    const auto wanted = (pMode != nullptr && (int) std::lround(pMode->load()) != 0)
                        ? IAmyBackend::Kind::Hardware : IAmyBackend::Kind::Software;
    if (wanted != activeKind) { setMode(wanted); }   // setMode also (re)applies the board connection
    else
    {
        applyHardwareConnection();   // e.g. we just acquired the board token this block -> open it
        rebuildEngineFromModel();
    }
    // A rebuild re-emits osc1 with the baked (manual) LFO freq. In Sync mode that's
    // only a fallback — force streamAnalogParams to re-assert the tempo-derived Hz.
    lfoResyncPending.store(true, std::memory_order_relaxed);
}

void AmyPlugProcessor::saveUserPatch(const juce::String& name) { saveUserPatch(juce::String(), name); }

void AmyPlugProcessor::saveUserPatch(const juce::String& bank, const juce::String& name)
{
    std::lock_guard<std::recursive_mutex> lk(modelMutex);
    syncModelFromParams();          // capture the live preset into the model
    if (! patchLib.save(bank, name, model)) return;
    // What you just saved is, by definition, what you are on — and it is clean.
    loadedFactory.store(-1, std::memory_order_relaxed);
    loadedUserBank = bank;
    loadedUserName = name;
    presetDirty.store(false, std::memory_order_relaxed);
}

bool AmyPlugProcessor::loadUserPatch(const juce::String& name)
{
    return loadUserPatch(juce::String(), name);
}

bool AmyPlugProcessor::loadUserPatch(const juce::String& group, const juce::String& name)
{
    PatchModel preset;
    if (! patchLib.load(group, name, preset))
        return false;
    applyPreset(preset);            // moves every parameter -> the dirty mark trips; clear it below
    loadedFactory.store(-1, std::memory_order_relaxed);
    loadedUserBank = group;
    loadedUserName = name;
    presetDirty.store(false, std::memory_order_relaxed);
    return true;
}

int AmyPlugProcessor::importDx7Cartridge(const juce::File& file)
{
    return importDx7Cartridge(file, file.getFileNameWithoutExtension());
}

void AmyPlugProcessor::relabelLoadedPreset(const juce::String& bank, const juce::String& name)
{
    loadedFactory.store(-1, std::memory_order_relaxed);
    loadedUserBank = bank;
    loadedUserName = name;
}

int AmyPlugProcessor::importDx7Cartridge(const juce::File& file, const juce::String& bank)
{
    const auto voices = Dx7Import::parseFile(file);
    // The bank is the caller's choice — pre-filled with the cartridge's name in the UI,
    // but a user may just as well merge it into a bank they already keep.
    const juce::String group = bank;
    int imported = 0;
    juce::StringArray used;
    for (const auto& v : voices)
    {
        juce::String name = v.name.trim();
        if (name.isEmpty()) name = "DX7 Voice " + juce::String(imported + 1);
        // De-duplicate within the cartridge so each voice gets its own file.
        juce::String unique = name;
        for (int n = 2; used.contains(unique); ++n) unique = name + " " + juce::String(n);
        used.add(unique);

        patchLib.save(group, unique, Dx7Import::toPatchModel(v));
        ++imported;
    }
    return imported;
}

void AmyPlugProcessor::applyPreset(const PatchModel& preset)
{
    // Drive everything through the parameters so the host sees the change (UI,
    // automation, undo) and the existing rebuild/stream paths fire.
    auto setP = [this] (juce::StringRef id, float value)
    {
        if (auto* p = state.getParameter(id))
            p->setValueNotifyingHost(p->convertTo0to1(value));
    };

    const PatchModel::Synth s = preset.synths.empty() ? PatchModel::Synth {} : preset.synths.front();
    setP(params::id::patchA,       (float) s.patchNumber);
    setP(params::id::numVoices,    (float) s.numVoices);
    setP(params::id::filterCutoff, s.filterCutoff);
    setP(params::id::filterReso,   s.filterReso);
    setP(params::id::ampAttack,    s.ampAttack);
    setP(params::id::ampDecay,     s.ampDecay);
    setP(params::id::ampSustain,   s.ampSustain);
    setP(params::id::ampRelease,   s.ampRelease);
    setP(params::id::masterVolume, preset.masterVolume);
    setP(params::id::reverb,       preset.reverb);
    setP(params::id::chorus,       preset.chorus);
    setP(params::id::echo,         preset.echo);
    setP(params::id::reverbOn, preset.reverbOn ? 1.0f : 0.0f); setP(params::id::chorusOn, preset.chorusOn ? 1.0f : 0.0f);
    setP(params::id::echoOn,   preset.echoOn   ? 1.0f : 0.0f); setP(params::id::eqOn,     preset.eqOn     ? 1.0f : 0.0f);
    setP(params::id::crushOn,  preset.crushOn  ? 1.0f : 0.0f); setP(params::id::clipOn,   preset.clipOn   ? 1.0f : 0.0f);

    // Engine + analog (Juno) controls. Engine choice index: 0 Factory, 1 Analog, 2 FM.
    setP(params::id::engine, s.engine == PatchModel::Engine::FM     ? 2.0f
                           : s.engine == PatchModel::Engine::Analog ? 1.0f : 0.0f);
    const auto& a = s.analog;
    setP(params::id::oscAWave, (float) a.aWave);   setP(params::id::oscBWave, (float) a.bWave);
    setP(params::id::oscCWave, (float) a.cWave);   setP(params::id::oscDWave, (float) a.dWave);
    setP(params::id::oscAFreq, a.aFreq);           setP(params::id::oscBFreq, a.bFreq);
    setP(params::id::oscCFreq, a.cFreq);           setP(params::id::oscDFreq, a.dFreq);
    setP(params::id::oscACoarse, (float) a.aCoarse); setP(params::id::oscBCoarse, (float) a.bCoarse);
    setP(params::id::oscCCoarse, (float) a.cCoarse); setP(params::id::oscDCoarse, (float) a.dCoarse);
    setP(params::id::oscAFine, (float) a.aFine);     setP(params::id::oscBFine, (float) a.bFine);
    setP(params::id::oscCFine, (float) a.cFine);     setP(params::id::oscDFine, (float) a.dFine);
    setP(params::id::oscADuty, a.aDuty);           setP(params::id::oscBDuty, a.bDuty);
    setP(params::id::oscCDuty, a.cDuty);           setP(params::id::oscDDuty, a.dDuty);
    setP(params::id::oscALevel, a.aLevel);         setP(params::id::oscBLevel, a.bLevel);
    setP(params::id::oscCLevel, a.cLevel);         setP(params::id::oscDLevel, a.dLevel);
    setP(params::id::lfoWave, (float) a.lfoWave);  setP(params::id::lfoFreq, a.lfoFreq);
    setP(params::id::lfoToPitch, a.lfoToPitch);    setP(params::id::lfoToPwm, a.lfoToPwm);
    setP(params::id::lfoToFilter, a.lfoToFilter);
    setP(params::id::lfoMode, (float) a.lfoMode);  setP(params::id::lfoSyncRate, (float) a.lfoSyncRate);
    setP(params::id::vcfType, (float) a.filterType);
    setP(params::id::vcfKbd, a.vcfKbd);            setP(params::id::vcfEnv, a.vcfEnv);
    setP(params::id::vcfAttack, a.vcfA);  setP(params::id::vcfDecay, a.vcfD);
    setP(params::id::vcfSustain, a.vcfS); setP(params::id::vcfRelease, a.vcfR);
    setP(params::id::eqLow, preset.eqLow); setP(params::id::eqMid, preset.eqMid);
    setP(params::id::eqHigh, preset.eqHigh);
    setP(params::id::reverbSize, preset.reverbSize);   setP(params::id::reverbDamping, preset.reverbDamping);
    setP(params::id::chorusRate, preset.chorusRate);   setP(params::id::chorusDepth, preset.chorusDepth);
    setP(params::id::echoTime, preset.echoTime);       setP(params::id::echoFeedback, preset.echoFeedback);
    setP(params::id::echoTone, preset.echoTone);
    setP(params::id::clipDrive, preset.clipDrive);
    setP(params::id::bcFreq, preset.bcFreq);   setP(params::id::bcBits, preset.bcBits);
    setP(params::id::outputGain, preset.outputGain);
    setP(params::id::glide, preset.glide);
    setP(params::id::voiceMode, (float) preset.voiceMode);
    setP(params::id::unisonVoices, (float) preset.unisonVoices);
    setP(params::id::unisonDetune, preset.unisonDetune);

    // FM (DX7) controls.
    const auto& fm = s.fm;
    setP(params::id::fmAlgorithm, (float) (fm.algorithm - 1));   // algo 1..32 -> choice index 0..31
    setP(params::id::fmFeedback,  fm.feedback);
    for (int e = 0; e < 4; ++e)
    {
        setP(params::id::fmPitchEg('r', e + 1), fm.pitchEgRate[e]);
        setP(params::id::fmPitchEg('l', e + 1), fm.pitchEgLevel[e]);
    }
    setP(params::id::fmLfoSpeed, fm.lfoSpeed);
    setP(params::id::fmLfoWave,  (float) fm.lfoWave);   // choice index 0..5
    setP(params::id::fmLfoPmd,   fm.lfoPmd);
    setP(params::id::fmLfoAmd,   fm.lfoAmd);
    setP(params::id::fmLfoPms,   (float) fm.lfoPms);
    setP(params::id::fmTranspose, (float) fm.transpose);
    for (int i = 0; i < PatchModel::kFmOps; ++i)
    {
        const int op = i + 1;
        const auto& o = fm.ops[i];
        setP(params::id::fmOp(op, "coarse"), (float) o.coarse);
        setP(params::id::fmOp(op, "fine"),   (float) o.fine);
        setP(params::id::fmOp(op, "detune"), (float) o.detune);
        setP(params::id::fmOp(op, "outlvl"), (float) o.outputLevel);
        for (int e = 0; e < 4; ++e)
        {
            setP(params::id::fmOp(op, ("r" + juce::String(e + 1)).toRawUTF8()), o.egRate[e]);
            setP(params::id::fmOp(op, ("l" + juce::String(e + 1)).toRawUTF8()), o.egLevel[e]);
        }
        setP(params::id::fmOp(op, "fixed"),   o.fixedFreq ? 1.0f : 0.0f);
        setP(params::id::fmOp(op, "ams"),     (float) o.ampModSens);   // choice index 0..3
        setP(params::id::fmOp(op, "vel"),     (float) o.velSens);      // 0..7
    }
}

bool AmyPlugProcessor::loadFactoryPatchIntoEditor(int patchNumber)
{
    // Decode a built-in preset's wire string into the editable engine and push it to
    // the knobs. DX7/ALGO patches -> the FM tab; Juno analog patches -> the Juno tab.
    // We keep the user's current FX/output settings and only replace the synth graph.
    if (patchNumber < 0 || patchNumber >= kBuiltinPatchCount) return false;
    const juce::String wire { kBuiltinPatchCommands[patchNumber] };

    std::lock_guard<std::recursive_mutex> lk(modelMutex);
    syncModelFromParams();                       // capture current state (FX, etc.)
    if (model.synths.empty()) model.synths.push_back({});
    auto& s = model.synths[0];

    // ⚠️ The patch's OWN chorus and EQ are deliberately NOT applied here, even though
    // factoryFxFromWire can read them. Carrying them across was tried and MEASURED WORSE:
    // selecting a factory preset does not play the patch's FX either — toWireMessages emits
    // our global `k`/`x` after the patch, overwriting them — so the preset you hear has no
    // chorus and a flat EQ. Adding them on To Editor therefore moved the sound FURTHER
    // apart, not closer: rendered RMS against the same preset selected from the browser went
    // from 1.35x to 6.94x on patch 1 and 7.82x on patch 20, and every decoded patch arrived
    // with full chorus and a +7 dB low shelf that were never audible before.
    //
    // The two paths have to be made to agree at the SELECTION end instead — adopt the
    // patch's FX when the patch is loaded, so browsing a Juno preset gives you the chorus it
    // was voiced with. That changes how every factory preset sounds, so it is a decision,
    // not a fix. factoryFxFromWire and its tests stay for it.

    PatchModel::FmParams fm;
    if (factoryFmWireToParams(wire, fm))
    {
        s.engine = PatchModel::Engine::FM;
        s.fm     = fm;
        applyPreset(model);                      // engine=FM + the operator knobs
        return true;
    }

    PatchModel::AnalogParams an;
    if (factoryAnalogWireToParams(wire, an))
    {
        s.engine = PatchModel::Engine::Analog;
        s.analog = an;
        // VCF freq/reso and the amp ADSR are stored as macros (reused params), so
        // mirror them for applyPreset to reach filterCutoff/filterReso + amp env.
        s.filterCutoff = an.vcfFreq; s.filterReso = an.vcfReso;
        s.ampAttack = an.ampA; s.ampDecay = an.ampD; s.ampSustain = an.ampS; s.ampRelease = an.ampR;
        applyPreset(model);                      // engine=Analog + the Juno knobs
        return true;
    }
    return false;                                // piano / amyboard / unknown structure
}

void AmyPlugProcessor::parameterChanged(const juce::String& id, float newValue)
{
    // Selecting a factory patch — from the browser or from host automation — IS loading a
    // preset: the identity becomes that patch and the dirty mark clears. Atomics only;
    // this can run on the audio thread. (A user-preset load also moves patchA and lands
    // here first; loadUserPatch then overrides the identity, so the final state is right.)
    if (id == params::id::patchA)
    {
        loadedFactory.store((int) std::lround(newValue), std::memory_order_relaxed);
        presetDirty.store(false, std::memory_order_relaxed);
    }
    // Everything (incl. the Software/Hardware mode switch, which may amy_start/stop)
    // is applied on the message thread in handleAsyncUpdate — never inline here,
    // since this can fire from the audio thread under host automation.
    triggerAsyncUpdate();
}

PresetRef AmyPlugProcessor::loadedPreset() const
{
    const int f = loadedFactory.load(std::memory_order_relaxed);
    if (f >= 0) return PresetRef::factory(f);
    return PresetRef::user(loadedUserBank, loadedUserName);
}

void AmyPlugProcessor::getStateInformation(juce::MemoryBlock& dest)
{
    // Make the model reflect the live parameter values, then persist BOTH the
    // APVTS and the PatchModel so recall is complete. Locked: the host may call this
    // concurrently with a message-thread rebuild (both touch `model`).
    std::lock_guard<std::recursive_mutex> lk(modelMutex);
    syncModelFromParams();
    juce::ValueTree root { "AMYplugState" };
    root.appendChild(state.copyState(), nullptr);
    root.appendChild(model.toValueTree(), nullptr);
    // Remember the AMYboard MIDI-out + serial REPL port so the connection recalls.
    if (auto* hw = hardwareBackend(); hw != nullptr)
    {
        if (hw->isConnected())      root.setProperty("hwDevice", hw->connectedName(), nullptr);
        if (hw->serialConnected())  root.setProperty("hwSerial", hw->serialPortName(), nullptr);
    }
    root.setProperty("uiScale", uiScale, nullptr);     // editor size (view preference)
    root.setProperty("helpTips", helpTips, nullptr);   // tooltips on/off (view preference)
    // The loaded preset's NAME rides with the sound. Without this a reload brought the
    // parameters back and left the browser field saying nothing.
    {
        const auto ref = loadedPreset();
        root.setProperty("presetSource", ref.isFactory() ? "factory" : ref.isUser() ? "user" : "", nullptr);
        root.setProperty("presetFactory", ref.factoryIndex, nullptr);
        root.setProperty("presetBank",    ref.bank, nullptr);
        root.setProperty("presetName",    ref.name, nullptr);
        root.setProperty("presetDirty",   isPresetDirty(), nullptr);
    }
    if (auto xml = root.createXml()) copyXmlToBinary(*xml, dest);
}

void AmyPlugProcessor::setStateInformation(const void* data, int size)
{
    if (auto xml = getXmlFromBinary(data, size))
    {
        std::lock_guard<std::recursive_mutex> lk(modelMutex);   // fromValueTree + rebuild touch `model`
        auto root = juce::ValueTree::fromXml(*xml);
        if (auto apvtsTree = root.getChildWithName(state.state.getType()); apvtsTree.isValid())
            state.replaceState(apvtsTree);
        if (auto patchTree = root.getChildWithName(PatchModel::kStateType); patchTree.isValid())
            model.fromValueTree(patchTree);
        rebuildEngineFromModel();   // recreate exact AMY state from the model

        // Remember the saved AMYboard ports but DON'T open them here — opening is gated on
        // being in Hardware mode AND owning the board (applyHardwareConnection). The restored
        // mode param drives the async setMode, which opens the port only if this instance
        // recalls as Hardware and wins the board. A Software-recalled instance thus never
        // grabs the board (the recall-hijack bug). See docs/HARDWARE_MODE.md.
        setDesiredHardwarePorts(root.getProperty("hwDevice", juce::String()).toString(),
                                root.getProperty("hwSerial", juce::String()).toString());
        // Defaults to 100 so a session written before the size picker existed still opens
        // at the design size. Goes through the setter, so a nonsense value is clamped.
        setUiScalePercent((int) root.getProperty("uiScale", 100));
        // ⚠️ Seed the adoption guard with the RESTORED patch number. Without this the next
        // async update would treat the restored session as a fresh selection and stamp the
        // factory patch's settings over the ones the session saved — silently breaking
        // recall for anyone who tweaked the filter or the envelope on a factory preset.
        if (auto* pa = state.getRawParameterValue(params::id::patchA))
            lastAdoptedPatch = (int) std::lround(pa->load());
        // Defaults to ON, so a session written before the "?" toggle existed opens with
        // tooltips available rather than silently suppressed.
        setHelpTipsEnabled((bool) root.getProperty("helpTips", true));

        // Restore the loaded-preset identity AFTER replaceState: restoring the tree moved
        // every parameter and so tripped the dirty mark. Re-resolve by NAME and stop — never
        // reload the preset here; the session's own values are what the user last heard.
        // A session from before identity existed falls back to "the factory patch patchA
        // says", which is what its browser was showing when it was saved.
        const juce::String src = root.getProperty("presetSource", juce::String()).toString();
        if (src == "user")
        {
            loadedFactory.store(-1, std::memory_order_relaxed);
            loadedUserBank = root.getProperty("presetBank", juce::String()).toString();
            loadedUserName = root.getProperty("presetName", juce::String()).toString();
        }
        else
        {
            int f = (int) root.getProperty("presetFactory", -1);
            if (src != "factory" || f < 0)
                if (auto* p = state.getRawParameterValue(params::id::patchA)) f = (int) std::lround(p->load());
            loadedFactory.store(f, std::memory_order_relaxed);
            loadedUserBank.clear(); loadedUserName.clear();
        }
        presetDirty.store((bool) root.getProperty("presetDirty", false), std::memory_order_relaxed);
    }
}

juce::AudioProcessorEditor* AmyPlugProcessor::createEditor()
{
    return new AmyPlugEditor(*this);
}
} // namespace amyplug

// JUCE plugin entry point.
juce::AudioProcessor* JUCE_CALLTYPE createPluginFilter()
{
    return new amyplug::AmyPlugProcessor();
}
