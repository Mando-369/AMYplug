// SPDX-License-Identifier: AGPL-3.0-or-later OR MIT
//
// The host gestures of every knob in AMYplugFX's editor; see GestureTests.cpp.
#include <catch2/catch_test_macros.hpp>

#include "fx/FxProcessor.h"
#include "gesture_check.h"

TEST_CASE("every FX knob gives the host one complete gesture", "[fx][gestures]")
{
    juce::ScopedJuceInitialiser_GUI juceInit;
    amyplug::FxProcessor proc;
    gesturecheck::sliders(proc,
        [&] { return std::unique_ptr<juce::AudioProcessorEditor>(proc.createEditorAndMakeActive()); },
        22,
        [](bool ok, const juce::String& what)
        {
            std::printf("  [%s] %s\n", ok ? "pass" : "FAIL", what.toRawUTF8());
            INFO(what.toStdString());
            CHECK(ok);
        });
}
