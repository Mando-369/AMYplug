#pragma once
// Host gestures of every knob in an editor, driven with synthetic mouse events in JUCE's order while the host's
// parameterGestureChanged is counted (KB JUCE-UI-Draw__Hand-drawn-components section 1). Project-neutral, from Zygos
// (173dbdc). Why it exists: a gesture left open makes Logic treat the parameter as still touched
// and drop clicks.

#include <algorithm>
#include <cstdio>
#include <functional>
#include <memory>
#include <vector>

#include <juce_audio_processors/juce_audio_processors.h>

namespace gesturecheck
{
/** What the host sees: begins, ends and the deepest nesting, per parameter. */
struct Host : juce::AudioProcessorParameter::Listener
{
    explicit Host (juce::AudioProcessor& p) : proc (p)
    {
        for (auto* q : proc.getParameters()) q->addListener (this);
        clear();
    }
    ~Host() override { for (auto* q : proc.getParameters()) q->removeListener (this); }

    void parameterValueChanged (int, float) override {}
    void parameterGestureChanged (int index, bool starting) override
    {
        const auto i = (size_t) index;
        starting ? ++begins[i] : ++ends[i];
        deepest = juce::jmax (deepest, begins[i] - ends[i]);
        shallowest = juce::jmin (shallowest, begins[i] - ends[i]);
    }
    void clear()
    {
        begins.assign ((size_t) proc.getParameters().size(), 0);
        ends = begins;
        deepest = shallowest = 0;
    }
    int total() const { int n = 0; for (int b : begins) n += b; return n; }
    /** Every begin has its end, none nested, none ended twice. */
    bool clean() const { return begins == ends && deepest <= 1 && shallowest >= 0; }
    bool complete (int gestures) const { return clean() && total() == gestures; }

    juce::AudioProcessor& proc;
    std::vector<int> begins, ends;
    int deepest = 0, shallowest = 0;
};

/** One mouse over one component; pos is relative to its centre. */
struct Hand
{
    explicit Hand (juce::Component& comp) : c (comp), down (comp.getLocalBounds().toFloat().getCentre()) {}

    juce::MouseEvent event (juce::Point<float> offset, int key, bool button, int clicks = 1) const
    {
        using Src = juce::MouseInputSource;
        static juce::int64 clock = juce::Time::currentTimeMillis();
        const juce::Time now (clock += 20);   // JUCE drops a wheel event with the last one's time
        return { juce::Desktop::getInstance().getMainMouseSource(), down + offset,
                 juce::ModifierKeys (key | (button ? (int) juce::ModifierKeys::leftButtonModifier : 0)),
                 Src::defaultPressure, Src::defaultOrientation, Src::defaultRotation, Src::defaultTiltX, Src::defaultTiltY,
                 &c, &c, now, down, now, clicks, offset.getDistanceFromOrigin() > 0.5f };
    }
    void press (int key = 0)                         { c.mouseDown (event ({}, key, true)); }
    void drag (juce::Point<float> to, int key = 0)   { c.mouseDrag (event (to, key, true)); }
    void release (juce::Point<float> at, int key = 0) { c.mouseUp (event (at, key, true)); }
    void move (juce::Point<float> to)                { c.mouseMove (event (to, 0, false)); }
    void doubleClick()                               { c.mouseDoubleClick (event ({}, 0, true, 2)); }
    void wheel (float dy)
    {
        juce::MouseWheelDetails w;
        w.deltaX = 0.0f; w.deltaY = dy; w.isReversed = false; w.isSmooth = false; w.isInertial = false;
        c.mouseWheelMove (event ({}, 0, false), w);
    }
    juce::Component& c;
    juce::Point<float> down;
};

/** Only what a hand could reach: hidden controls are skipped. */
inline void collectSliders (juce::Component& root, std::vector<juce::Slider*>& out)
{
    for (auto* c : root.getChildren())
    {
        if (! c->isVisible()) continue;
        if (auto* s = dynamic_cast<juce::Slider*> (c)) out.push_back (s);
        collectSliders (*c, out);
    }
}

/** Closes an editor in a host's order. */
inline void close (juce::AudioProcessor& proc, std::unique_ptr<juce::AudioProcessorEditor>& ed)
{
    proc.editorBeingDeleted (ed.get());
    ed.reset();
}

using Check = std::function<void (bool, const juce::String&)>;

/** Every slider in the editor that `create` builds. Expects `knobs` of them. */
inline void sliders (juce::AudioProcessor& proc, const std::function<std::unique_ptr<juce::AudioProcessorEditor>()>& create,
                     int knobs, const Check& check)
{
    Host host (proc);
    auto ed = create();
    std::vector<juce::Slider*> all;
    collectSliders (*ed, all);
    const int n = (int) all.size();
    check (n == knobs, "the editor has " + juce::String (knobs) + " knobs (" + juce::String (n) + ")");

    enum { oneDrag, lostPress, lostWheel, plainWheel, keys, altClick, dbl, numCases };
    int ok[numCases] {};
    const juce::Point<float> up (0.0f, -60.0f), none;   // far enough for a knob of four steps

    for (auto* s : all)
    {
        const auto mid = [s] { s->setValue (s->proportionOfLengthToValue (0.5), juce::sendNotificationSync); };
        Hand h (*s);

        mid(); host.clear();
        const double v0 = s->getValue();
        h.press(); h.drag (up); h.release (up);
        const double plain = s->getValue();
        ok[oneDrag] += plain > v0 && host.complete (1);

        mid(); host.clear();   // the release is lost, the next press must close that drag
        h.press(); h.drag (up);
        h.press(); h.drag (up); h.release (up);
        ok[lostPress] += host.complete (2);

        mid(); host.clear();   // the release is lost, then a wheel step
        h.press(); h.drag (up); h.wheel (-0.2f); h.press(); h.release (none);
        ok[lostWheel] += host.complete (2);

        mid(); host.clear();
        h.wheel (0.2f);
        ok[plainWheel] += s->getValue() > v0 && host.complete (1);

        bool same = true;      // a key held must not change how the knob moves
        for (int key : { (int) juce::ModifierKeys::commandModifier, (int) juce::ModifierKeys::ctrlModifier,
                         (int) juce::ModifierKeys::altModifier })
        {
            mid();
            h.press (key); h.drag (up * 0.5f, key); h.drag (up, key); h.release (up, key);
            same = same && std::abs (s->getValue() - plain) <= 1.0e-6 * juce::jmax (1.0, std::abs (plain));
        }
        ok[keys] += same;

        const double def = s->getDoubleClickReturnValue();
        s->setValue (s->proportionOfLengthToValue (0.37), juce::sendNotificationSync);
        if (juce::approximatelyEqual (s->getValue(), def))   // a coarse step landed on the default
            s->setValue (s->proportionOfLengthToValue (0.8), juce::sendNotificationSync);
        const double off = s->getValue();
        h.press (juce::ModifierKeys::altModifier); h.release (none, juce::ModifierKeys::altModifier);
        const bool stayed = juce::approximatelyEqual (s->getValue(), off) && ! juce::approximatelyEqual (off, def);
        ok[altClick] += stayed;
        if (! stayed) std::printf ("    (%s: %.12g became %.12g on an alt-click, default %.12g)\n", s->getTooltip().toRawUTF8(), off, s->getValue(), def);

        host.clear();
        h.doubleClick();
        // a millionth of the travel: the parameter's float range rounds (0.5 ms comes back as 0.4999997)
        const bool back = std::abs (s->valueToProportionOfLength (s->getValue()) - s->valueToProportionOfLength (def)) < 1.0e-6 && host.complete (1);
        ok[dbl] += back;
        if (! back) std::printf ("    (%s: %.9g for a default of %.9g, %d gesture(s))\n", s->getTooltip().toRawUTF8(), s->getValue(), def, host.total());
    }
    const auto all_ = [&] (int which, const char* what)
    { check (ok[which] == n && n > 0, juce::String (what) + " (" + juce::String (ok[which]) + " of " + juce::String (n) + ")"); };
    all_ (oneDrag,    "a drag moves the knob in one complete gesture");
    all_ (lostPress,  "a press after a lost release closes the open gesture first");
    all_ (lostWheel,  "a wheel step after a lost release nests no second gesture");
    all_ (plainWheel, "a wheel step moves the knob in one complete gesture");
    all_ (keys,       "cmd, ctrl or alt held changes nothing about a drag");
    all_ (altClick,   "alt-click does not reset");
    all_ (dbl,        "a double-click returns the default in one complete gesture");

    host.clear();              // the editor closes with every knob held
    for (auto* s : all) { Hand h (*s); h.press(); h.drag (up); }
    const int opened = host.total();
    close (proc, ed);
    int closed = 0;
    for (size_t i = 0; i < host.begins.size(); ++i) closed += juce::jmin (host.begins[i], host.ends[i]);
    check (opened == n && closed == n && host.clean(), "an editor closed mid-drag ends every knob's gesture ("
               + juce::String (closed) + " of " + juce::String (opened) + ")");
}
} // namespace gesturecheck
