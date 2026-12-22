// SPDX-License-Identifier: AGPL-3.0-or-later OR MIT
#pragma once

#include <juce_audio_processors/juce_audio_processors.h>
#include <memory>

namespace amyplug
{
// The slider behind every knob, in the synth and in AMYplugFX. It owns its parameter binding, so
// the host gesture is always ended: a SliderAttachment beside the knob dies first, and a drag still
// open when the editor closed never sent its end. Logic then treats the parameter as still touched
// and drops clicks (Code Repo/JUCE-UI-Draw__Hand-drawn-components §1).
//
// Off on purpose: cmd, ctrl or alt swapping to velocity mode, alt-click as a reset, and a wheel
// step inside a drag whose release was lost (it nested a second gesture).
class KnobSlider : public juce::Slider
{
public:
    explicit KnobSlider(SliderStyle style = RotaryHorizontalVerticalDrag)
        : juce::Slider(style, TextBoxBelow)
    {
        setVelocityBasedMode(false);
        setVelocityModeParameters(1.0, 1, 0.0, false);   // no key swaps to velocity mode
    }

    ~KnobSlider() override
    {
        onDragStart = nullptr;     // nothing calls back into an editor that is going away
        onDragEnd = nullptr;
        onValueChange = nullptr;
        attachment.reset();
        if (dragIsOpen && param != nullptr) param->endChangeGesture();   // the Slider base would never send it
    }

    // Once per knob. Double-click returns the parameter's default.
    void bind(juce::AudioProcessorValueTreeState& state, const juce::String& paramId)
    {
        jassert(attachment == nullptr);
        param = state.getParameter(paramId);
        if (param == nullptr) { jassertfalse; return; }
        attachment = std::make_unique<juce::SliderParameterAttachment>(*param, *this, state.undoManager);
        setDoubleClickReturnValue(true, param->convertFrom0to1(param->getDefaultValue()), juce::ModifierKeys());
    }

    void mouseWheelMove(const juce::MouseEvent& e, const juce::MouseWheelDetails& wheel) override
    {
        if (!dragIsOpen) juce::Slider::mouseWheelMove(e, wheel);
    }

private:
    void startedDragging() override { dragIsOpen = true; }
    void stoppedDragging() override { dragIsOpen = false; }

    juce::RangedAudioParameter* param = nullptr;
    std::unique_ptr<juce::SliderParameterAttachment> attachment;
    bool dragIsOpen = false;

    JUCE_DECLARE_NON_COPYABLE_WITH_LEAK_DETECTOR(KnobSlider)
};
} // namespace amyplug
