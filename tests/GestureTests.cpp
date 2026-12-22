// SPDX-License-Identifier: AGPL-3.0-or-later OR MIT
//
// The host gestures of every knob in the synth's editor, tab by tab, with synthetic mouse events
// on the real editor. A gesture left open makes Logic treat the parameter as still touched and
// drop clicks (found on another plug-in, 2026-12-20). docs/TESTS.md says what each case is for.
#include <catch2/catch_test_macros.hpp>

#include "AmyPlugProcessor.h"
#include "AmyPlugEditor.h"
#include "gesture_check.h"

TEST_CASE("every synth knob gives the host one complete gesture", "[ui][gestures]")
{
    juce::ScopedJuceInitialiser_GUI juceInit;
    amyplug::AmyPlugProcessor proc;

    // Tabs as in AmyPlugEditor::Tab; OUT GAIN is in the header on every one of them.
    const struct { int tab; const char* name; int knobs; } pages[] = {
        { 0, "Presets", 1 }, { 1, "Juno", 41 }, { 2, "DX7 1", 32 }, { 3, "DX7 2", 25 },
        { 4, "DX7 3", 25 }, { 5, "DX7 4", 14 }, { 6, "FX-Master", 18 }, { 7, "AMYboard", 1 } };

    for (const auto& page : pages)
    {
        std::printf("%s\n", page.name);
        gesturecheck::sliders(proc,
            [&]
            {
                std::unique_ptr<juce::AudioProcessorEditor> ed(proc.createEditorAndMakeActive());
                dynamic_cast<amyplug::AmyPlugEditor*>(ed.get())->selectTab(page.tab);
                return ed;
            },
            page.knobs,
            [&page](bool ok, const juce::String& what)
            {
                std::printf("  [%s] %s\n", ok ? "pass" : "FAIL", what.toRawUTF8());
                INFO(page.name << ": " << what.toStdString());
                CHECK(ok);
            });
    }
}
