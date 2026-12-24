/*
    Surge XT editor as ui.wasm. Parts from open-webclap's ports/surge-xt/ui_main.cpp (MIT, LICENSE-open-webclap).

    The stand-in processor is Surge's own SurgeSynthProcessor, a full engine that never plays: the editor reads and
    writes SurgeSynthesizer and SurgePatch far beyond parameters, and its displays run the engine's code. The bridge
    carries parameters and macros. The glue here:

      - what process() would do for the editor runs every frame: queued patch, wavetable and effect loads
      - an edit that isn't a parameter goes to the module on its own if surge_frames.h has a frame for it (modulation,
        LFO shapes, parameter options), otherwise as the whole state, which restarts what sounds (struct Sync)
      - meters, voice count, tempo and the oscilloscope's audio come from the module
      - notes and wheels of the on-screen keyboard, MIDI learn and the zoom are sent
*/

#include <emscripten.h>

#include <wclap_juce/editor.h>
#include <wclap_juce/editor_bridge.h>

#include "PatchDB.h"
#include "SurgeSynthEditor.h"
#include "WebFonts.h"
#include "surge_frames.h"

EM_JS (void, wclap_js_send, (const void* data, int size), {
    const host = Module["webclapHost"];
    if (host && host.send) host.send (HEAPU8.slice (data, data + size));
});

namespace
{
/** The plugin window: follows the editor's size, with a scale transform applied (Surge's zoom). */
struct Window final : juce::Component, private juce::ComponentListener
{
    explicit Window (std::unique_ptr<juce::AudioProcessorEditor> e) : editor (std::move (e))
    {
        addAndMakeVisible (*editor);
        editor->addComponentListener (this);
        fit();
    }

    ~Window() override { editor->removeComponentListener (this); }

    void fit()
    {
        editor->setTopLeftPosition (0, 0);
        const auto bounds = editor->getBoundsInParent();
        setSize (bounds.getRight(), bounds.getBottom());
    }

    void componentMovedOrResized (juce::Component&, bool, bool) override { fit(); }

    std::unique_ptr<juce::AudioProcessorEditor> editor;
};

/** What the module has beside parameter values, to send only what changed. */
class Sync final : private juce::AudioProcessorListener
{
public:
    Sync (surge_wclap::Processor& p, juce::webclap::ProcessorBridge& b) : processor (p), bridge (b), synth (*p.surge)
    {
        processor.addListener (this);
        fxDisableIndex = processor.paramsByID[synth.idForParameter (&synth.storage.getPatch().fx_disable)]->getParameterIndex();
        capture();
    }

    ~Sync() override { processor.removeListener (this); }

    /** The module has what the editor has now. */
    void capture()
    {
        known = read();
        readValues();
        rest = readRest();
    }

    /** Sends what changed. False if that takes the whole state, which the caller sends. */
    bool sendChanges()
    {
        if (valuesChangedSilently() || readRest() != rest)
            return false;

        auto now = read();
        const auto& patch = synth.storage.getPatch();

        if (! equal (now.routings, known.routings))
            send (surge_wclap::routings, now.routings.data(), now.routings.size() * sizeof (surge_wclap::RoutingFrame));

        std::vector<surge_wclap::FlagsFrame> flags;
        for (size_t i = 0; i < now.flags.size(); ++i)
            if (! (now.flags[i] == known.flags[i]))
                flags.push_back (now.flags[i]);
        if (! flags.empty())
            send (surge_wclap::flags, flags.data(), flags.size() * sizeof (flags[0]));

        for (int scene = 0; scene < n_scenes; ++scene)
            for (int lfo = 0; lfo < n_lfos; ++lfo)
            {
                const auto i = (size_t) (scene * n_lfos + lfo);
                if (! equal (now.steps[i], known.steps[i]))
                    sendModulator (surge_wclap::stepSeq, scene, lfo, &patch.stepsequences[scene][lfo], sizeof (StepSequencerStorage));
                if (! equal (now.segments[i], known.segments[i]))
                    sendModulator (surge_wclap::mseg, scene, lfo, &patch.msegs[scene][lfo], sizeof (MSEGStorage));
                if (now.formulas[i] != known.formulas[i])
                    sendModulator (surge_wclap::formula, scene, lfo, now.formulas[i].data(), now.formulas[i].size());
            }

        if (now.fxDisable != known.fxDisable)
            send (surge_wclap::fxDisable, &now.fxDisable, sizeof (now.fxDisable));

        known = std::move (now);
        return true;
    }

    /** A value that came from the module. */
    void remoteValue (juce::uint32 id)
    {
        if (auto* parameter = bridge.findParameter (id))
            remoteValue (*parameter);
    }
    void remoteValue (const juce::AudioProcessorParameter& parameter)
    {
        values[(size_t) parameter.getParameterIndex()] = parameter.getValue();
    }

private:
    using Bytes = std::vector<char>;

    struct Data
    {
        std::vector<surge_wclap::RoutingFrame> routings;
        std::vector<surge_wclap::FlagsFrame> flags;
        std::array<Bytes, n_scenes * n_lfos> steps, segments;
        std::array<std::string, n_scenes * n_lfos> formulas;
        int32_t fxDisable = 0;
    };

    template <typename T>
    static bool equal (const std::vector<T>& a, const std::vector<T>& b)
    {
        return a.size() == b.size() && (a.empty() || std::memcmp (a.data(), b.data(), a.size() * sizeof (T)) == 0);
    }

    template <typename T>
    static Bytes bytesOf (const T& object)
    {
        const auto* data = reinterpret_cast<const char*> (&object);
        return { data, data + sizeof (T) };
    }

    Data read() const
    {
        Data d;
        auto& patch = synth.storage.getPatch();

        for (int list = 0; list < surge_wclap::numRoutingLists; ++list)
            for (const auto& routing : surge_wclap::routingList (patch, list))
            {
                surge_wclap::RoutingFrame f;
                std::memset (&f, 0, sizeof (f)); // padding too, it is compared
                f.list = list;
                f.routing.source_id = routing.source_id;
                f.routing.destination_id = routing.destination_id;
                f.routing.depth = routing.depth;
                f.routing.muted = routing.muted;
                f.routing.source_index = routing.source_index;
                f.routing.source_scene = routing.source_scene;
                d.routings.push_back (f);
            }

        for (const auto* p : patch.param_ptr)
            if (p != nullptr)
                d.flags.push_back (surge_wclap::readFlags (*p));

        for (int scene = 0; scene < n_scenes; ++scene)
            for (int lfo = 0; lfo < n_lfos; ++lfo)
            {
                const auto i = (size_t) (scene * n_lfos + lfo);
                d.steps[i] = bytesOf (patch.stepsequences[scene][lfo]);
                d.segments[i] = bytesOf (patch.msegs[scene][lfo]);
                d.formulas[i] = patch.formulamods[scene][lfo].formulaString;
            }

        d.fxDisable = patch.fx_disable.val.i;
        return d;
    }

    void readValues()
    {
        values.clear();
        for (const auto* parameter : processor.getParameters())
            values.push_back (parameter->getValue());
    }

    /** Undo, paste, a new oscillator or effect: these set values without telling the host. */
    bool valuesChangedSilently() const
    {
        const auto& parameters = processor.getParameters();
        for (int i = 0; i < parameters.size(); ++i)
            if (i != fxDisableIndex && ! juce::approximatelyEqual (parameters[i]->getValue(), values[(size_t) i]))
                return true;
        return false;
    }

    static void removeElement (std::string& xml, const std::string& name)
    {
        for (size_t start; (start = findElement (xml, name)) != std::string::npos;)
        {
            const auto tagEnd = xml.find ('>', start);
            if (tagEnd == std::string::npos)
                return;
            auto end = tagEnd + 1;
            if (xml[tagEnd - 1] != '/')
            {
                const auto closing = "</" + name + ">";
                const auto found = xml.find (closing, tagEnd);
                if (found == std::string::npos)
                    return;
                end = found + closing.size();
            }
            xml.erase (start, end - start);
        }
    }

    static size_t findElement (const std::string& xml, const std::string& name)
    {
        for (auto start = xml.find ("<" + name); start != std::string::npos; start = xml.find ("<" + name, start + 1))
        {
            const auto next = xml[start + 1 + name.size()];
            if (next == ' ' || next == '>' || next == '/')
                return start;
        }
        return std::string::npos;
    }

    /** The rest of the state: the patch's XML without what read() and the parameters cover, or what is only a view, and
        what identifies wavetables and effect data. */
    std::string readRest() const
    {
        synth.populateDawExtraState();
        auto& patch = synth.storage.getPatch();

        void* data = nullptr;
        const auto size = patch.save_xml (&data);
        std::string xml (static_cast<const char*> (data), size);
        std::free (data);

        for (const auto* name : { "parameters", "stepsequences", "msegs", "formulae", "editor", "instanceZoomFactor", "isDirty",
                                  "tempoOnSave", "modwheel", "lastLoadedPath", "serialization" })
            removeElement (xml, name);

        // <entry i= bipolar= v= label=>: v is the macro's value, a parameter
        for (auto entry = xml.find ("<entry "); entry != std::string::npos; entry = xml.find ("<entry ", entry + 1))
            if (const auto value = xml.find (" v=\"", entry); value != std::string::npos && value < xml.find ('>', entry))
                xml.erase (value, xml.find ('"', value + 4) + 1 - value);

        const auto add = [&xml] (auto value) { xml += ' ' + std::to_string (value); };

        for (auto& scene : patch.scene)
            for (auto& osc : scene.osc)
            {
                add (osc.wtSnapshotsVersion);
                add (osc.wt.current_id);
                add (osc.wt.size);
                add (osc.wt.n_tables);
                add (osc.wt.flags);
                xml += ' ' + osc.wt.current_filename;

                // A script or a reslice changes the samples under the same name
                if (osc.wt.TableF32Data != nullptr && osc.wt.everBuilt)
                    for (size_t i = 0, step = std::max<size_t> (1, osc.wt.dataSizes / 512); i < osc.wt.dataSizes; i += step)
                        add (osc.wt.TableF32Data[i]);
            }

        for (const auto& fx : patch.fx)
            for (const auto& [key, blob] : fx.user_data)
            {
                xml += ' ' + key;
                add ((size_t) blob.get());
            }

        return xml;
    }

    void send (juce::uint8 type, const void* data, size_t size) { bridge.sendPluginFrame (type, data, size); }

    void sendModulator (juce::uint8 type, int32_t scene, int32_t lfo, const void* data, size_t size)
    {
        Bytes frame (2 * sizeof (int32_t) + size);
        std::memcpy (frame.data(), &scene, sizeof (scene));
        std::memcpy (frame.data() + sizeof (scene), &lfo, sizeof (lfo));
        std::memcpy (frame.data() + 2 * sizeof (int32_t), data, size);
        send (type, frame.data(), frame.size());
    }

    void audioProcessorParameterChanged (juce::AudioProcessor*, int index, float) override
    {
        values[(size_t) index] = processor.getParameters()[index]->getValue(); // the bridge sends it
    }
    void audioProcessorChanged (juce::AudioProcessor*, const ChangeDetails&) override {}

    surge_wclap::Processor& processor;
    juce::webclap::ProcessorBridge& bridge;
    SurgeSynthesizer& synth;
    int fxDisableIndex = -1;
    Data known;
    std::vector<float> values;
    std::string rest;
};

struct App
{
    std::unique_ptr<juce::ScopedJuceInitialiser_GUI> juce;
    std::unique_ptr<surge_wclap::Processor> processor;
    std::unique_ptr<juce::webclap::ProcessorBridge> bridge;
    std::unique_ptr<Sync> sync;
    std::unique_ptr<Window> window;
    int lastWidth = 0, lastHeight = 0;
    int32_t sentZoom = -1, keptZoom = -1, sentScope = -1;
    surge_wclap::LearnFrame sentLearn;
    surge_wclap::SettingsFrame sentSettings;
    bool zoomAnswered = false;
    double pixelRatio = 1.0, startTime = -1.0;
};

App* app = nullptr;

void sendToHost (const void* data, size_t size) { wclap_js_send (data, (int) size); }

/** The editor's zoom in percent, where it streams it: the patch's dawExtraState. */
int32_t currentZoom()
{
    auto* editor = app->window != nullptr ? dynamic_cast<SurgeSynthEditor*> (app->window->editor.get()) : nullptr;

    if (editor == nullptr)
        return -1;

    auto& synth = *app->processor->surge;
    auto& des = synth.storage.getPatch().dawExtraState;
    const auto wasPopulated = des.isPopulated;
    editor->populateForStreaming (&synth);
    des.isPopulated = wasPopulated;
    return (int32_t) des.editor.instanceZoomFactor;
}

void sendZoomIfChanged()
{
    const auto percent = currentZoom();

    if (percent > 0 && percent != app->sentZoom)
    {
        app->sentZoom = percent;
        app->bridge->sendPluginFrame (surge_wclap::zoom, &percent, sizeof (percent));
    }
}

void createWindow()
{
    // Where the editor looks for its instance's zoom when it is constructed
    if (app->keptZoom > 0)
        app->processor->surge->storage.getPatch().dawExtraState.editor.instanceZoomFactor = app->keptZoom;

    std::unique_ptr<juce::AudioProcessorEditor> editor (app->processor->createEditorIfNeeded());

    if (editor == nullptr)
        return;

    app->window = std::make_unique<Window> (std::move (editor));
    app->lastWidth = app->window->getWidth();
    app->lastHeight = app->window->getHeight();
    juce::webclap::setDesktop (app->lastWidth, app->lastHeight, app->pixelRatio);

    app->window->addToDesktop (0);
    app->window->setVisible (true);
    app->bridge->sendResize (app->lastWidth, app->lastHeight);
    app->sentZoom = currentZoom(); // the one it opened at, which the module has (or the default)
}

/** What the engine's process() does for the editor, once per frame. */
void runEngineChores()
{
    auto& synth = *app->processor->surge;
    synth.storage.patchDB->runQueuedWork();

    if (synth.hasQueuedLoads())
    {
        // Also while audio runs: that is the module's, this engine never plays
        synth.processAudioThreadOpsWhenAudioEngineUnavailable (true);
        synth.storage.markHostStateChanged();
    }
}

void sendNotes()
{
    using Midi = SurgeSynthProcessor::midiR;
    Midi m;

    while (app->processor->midiFromGUI.pop (m))
    {
        const auto channel = m.ch + 1;
        const auto send = [] (const juce::MidiMessage& message) { app->bridge->sendMidi (message); };

        if (m.type == Midi::NOTE)
            send (m.on ? juce::MidiMessage::noteOn (channel, m.note, (juce::uint8) juce::jlimit (1, 127, m.vel))
                       : juce::MidiMessage::noteOff (channel, m.note, (juce::uint8) juce::jlimit (0, 127, m.vel)));
        else if (m.type == Midi::PITCHWHEEL)
            send (juce::MidiMessage::pitchWheel (channel, juce::jlimit (0, 16383, m.cval + 8192)));
        else
            send (juce::MidiMessage::controllerEvent (channel, m.type == Midi::MODWHEEL ? 1 : 64, juce::jlimit (0, 127, m.cval)));
    }
}

void sendListening()
{
    auto& synth = *app->processor->surge;

    if (const surge_wclap::LearnFrame now { synth.learn_param_from_cc, synth.learn_macro_from_cc, synth.learn_param_from_note };
        ! (now == app->sentLearn))
    {
        app->sentLearn = now;
        app->bridge->sendPluginFrame (surge_wclap::learn, &now, sizeof (now));
    }

    if (const surge_wclap::SettingsFrame now { synth.storage.retriggerHeldNotesOnPatchChange, synth.midiSoftTakeover,
                                               (int32_t) synth.storage.smoothingMode, (int32_t) synth.storage.pitchSmoothingMode };
        ! (now == app->sentSettings))
    {
        app->sentSettings = now;
        app->bridge->sendPluginFrame (surge_wclap::settings, &now, sizeof (now));
    }

    if (const int32_t open = synth.storage.audioOut.subscribed(); open != app->sentScope)
    {
        app->sentScope = open;
        app->bridge->sendPluginFrame (surge_wclap::scope, &open, sizeof (open));
    }
}

/** A MIDI controller moved a parameter or macro of the module. */
void receiveControlled (const surge_wclap::ControlledFrame& f)
{
    auto& synth = *app->processor->surge;
    const auto& parameters = synth.storage.getPatch().param_ptr;

    if (f.index >= n_total_params && f.index < n_total_params + n_customcontrollers)
    {
        auto* macro = app->processor->macrosById[(size_t) (f.index - n_total_params)];
        macro->setValue (f.value);
        app->sync->remoteValue (*macro);
    }
    else if (f.index >= 0 && f.index < (int) parameters.size() && parameters[(size_t) f.index] != nullptr)
    {
        auto* parameter = parameters[(size_t) f.index];
        parameter->set_value_f01 (f.value);
        app->sync->remoteValue (*app->processor->paramsByID[synth.idForParameter (parameter)]);

        // Where the editor looks for it
        for (size_t i = 0; i < std::size (synth.refresh_ctrl_queue); ++i)
            if (synth.refresh_ctrl_queue[i] < 0 || synth.refresh_ctrl_queue[i] == f.index)
            {
                synth.refresh_ctrl_queue[i] = f.index;
                synth.refresh_ctrl_queue_value[i] = f.value;
                break;
            }
    }
}

void receiveFrame (juce::uint8 type, const juce::uint8* payload, size_t size)
{
    auto& synth = *app->processor->surge;

    if (type == surge_wclap::zoom && size == sizeof (int32_t))
    {
        std::memcpy (&app->keptZoom, payload, sizeof (int32_t));
        app->zoomAnswered = true;
    }
    else if (type == surge_wclap::meters && size == sizeof (surge_wclap::MetersFrame))
    {
        surge_wclap::MetersFrame m;
        std::memcpy (&m, payload, sizeof (m));
        std::memcpy (synth.vu_peak, m.vuPeak, sizeof (m.vuPeak));
        synth.cpu_level = m.cpuLevel;
        synth.storage.activeVoiceCount = m.voices;
        synth.time_data.tempo = m.tempo;
        synth.time_data.timeSigNumerator = m.timeSigNumerator;
        synth.time_data.timeSigDenominator = m.timeSigDenominator;
        synth.resetStateFromTimeData();
        if (m.midiUpdates != 0)
        {
            synth.modwheelCC = m.modWheel;
            synth.pitchbendMIDIVal = m.pitchBend;
            synth.sustainpedalCC = m.sustain;
            synth.hasUpdatedMidiCC = 1;
        }
        synth.audio_processing_active = m.running != 0;
        synth.processRunning = 0;
    }
    else if (type == surge_wclap::controlled)
    {
        for (size_t at = 0; at + sizeof (surge_wclap::ControlledFrame) <= size; at += sizeof (surge_wclap::ControlledFrame))
        {
            surge_wclap::ControlledFrame f;
            std::memcpy (&f, payload + at, sizeof (f));
            receiveControlled (f);
        }
    }
    else if (type == surge_wclap::audio)
    {
        std::vector<float> samples (size / sizeof (float));
        std::memcpy (samples.data(), payload, samples.size() * sizeof (float));
        synth.storage.audioOut.push (samples.data(), samples.data() + samples.size() / 2, samples.size() / 2);
    }
}
} // namespace

extern "C"
{
EMSCRIPTEN_KEEPALIVE void wclap_ui_set_screen (int width, int height)
{
    juce::webclap::setScreenSize (width, height);
}

EMSCRIPTEN_KEEPALIVE int wclap_ui_init (double pixelRatio)
{
    if (app != nullptr)
        return 1;

    app = new App();
    app->pixelRatio = pixelRatio;

    juce::webclap::registerFont (WebFonts::DejaVuSans_ttf, (size_t) WebFonts::DejaVuSans_ttfSize, true);
    juce::webclap::registerFont (WebFonts::DejaVuSansBold_ttf, (size_t) WebFonts::DejaVuSansBold_ttfSize);
    juce::webclap::setDesktop (16, 16, pixelRatio);

    app->juce = std::make_unique<juce::ScopedJuceInitialiser_GUI>();

    app->processor = std::make_unique<surge_wclap::Processor>();
    if (app->processor->surge == nullptr)
        return 0;
    app->processor->setRateAndBufferSizeDetails (48000.0, 512);
    app->processor->prepareToPlay (48000.0, 512);

    app->bridge = std::make_unique<juce::webclap::ProcessorBridge> (*app->processor, sendToHost);
    app->sync = std::make_unique<Sync> (*app->processor, *app->bridge);
    app->bridge->onRemoteValue = [] (juce::uint32 id, double) { app->sync->remoteValue (id); };
    app->bridge->onPluginFrame = receiveFrame;
    app->bridge->onRemoteState = []
    {
        // A learned controller arrives as a state too: learning is over
        auto& synth = *app->processor->surge;
        synth.learn_param_from_cc = synth.learn_macro_from_cc = synth.learn_param_from_note = -1;
        app->sync->capture();
    };
    app->bridge->sendStateChange = []
    {
        if (app->bridge->getSnapshotsReceived() == 0)
            return true; // the module's patch is about to replace this one
        if (app->sync->sendChanges())
            return true;
        app->sync->capture();
        return false;
    };

    // The editor follows in wclap_ui_frame, once the module's patch is in
    app->bridge->sendHello();

    const int32_t ask = 0;
    app->bridge->sendPluginFrame (surge_wclap::zoom, &ask, sizeof (ask));
    return 1;
}

/** Returns the number of dirty rectangles to copy to the canvas. */
EMSCRIPTEN_KEEPALIVE int wclap_ui_frame (double timeMs)
{
    if (app == nullptr || app->bridge == nullptr)
        return 0;

    if (app->startTime < 0)
        app->startTime = timeMs;

    runEngineChores();

    const auto answered = app->bridge->getSnapshotsReceived() > 0 && app->zoomAnswered;

    if (app->window == nullptr && (answered || timeMs - app->startTime > 1000.0))
        createWindow();

    const auto changed = juce::webclap::tick (timeMs);
    app->bridge->flush();
    sendNotes();
    sendListening();

    if (app->window != nullptr
        && (app->window->getWidth() != app->lastWidth || app->window->getHeight() != app->lastHeight))
    {
        app->lastWidth = app->window->getWidth();
        app->lastHeight = app->window->getHeight();
        app->bridge->sendResize (app->lastWidth, app->lastHeight);
        sendZoomIfChanged();
    }

    return changed ? (int) juce::webclap::getDirtyRects().size() : 0;
}

EMSCRIPTEN_KEEPALIVE void wclap_ui_set_desktop (int width, int height, double pixelRatio)
{
    if (app != nullptr)
        app->pixelRatio = pixelRatio;

    juce::webclap::setDesktop (width, height, pixelRatio);
}

EMSCRIPTEN_KEEPALIVE const uint8_t* wclap_ui_framebuffer() { return juce::webclap::getFramebuffer(); }
EMSCRIPTEN_KEEPALIVE int wclap_ui_framebuffer_width()      { return juce::webclap::getFramebufferWidth(); }
EMSCRIPTEN_KEEPALIVE int wclap_ui_framebuffer_height()     { return juce::webclap::getFramebufferHeight(); }

/** x, y, width, height per rectangle, physical pixels. */
EMSCRIPTEN_KEEPALIVE const int* wclap_ui_dirty_rects()
{
    return reinterpret_cast<const int*> (juce::webclap::getDirtyRects().data());
}

EMSCRIPTEN_KEEPALIVE void wclap_ui_mouse (int type, float x, float y, int buttons, int modifiers)
{
    juce::webclap::mouse ((juce::webclap::MouseEventType) type, x, y, buttons, modifiers);
}

EMSCRIPTEN_KEEPALIVE int wclap_ui_wheel (float x, float y, float deltaX, float deltaY, int isSmooth, int modifiers)
{
    return juce::webclap::wheel (x, y, deltaX, deltaY, isSmooth != 0, modifiers) ? 1 : 0;
}

EMSCRIPTEN_KEEPALIVE int wclap_ui_key (int isDown, int keyCode, int textCharacter, int modifiers)
{
    return juce::webclap::key (isDown != 0, keyCode, (juce::juce_wchar) textCharacter, modifiers) ? 1 : 0;
}

EMSCRIPTEN_KEEPALIVE void wclap_ui_focus (int hasFocus) { juce::webclap::focus (hasFocus != 0); }

EMSCRIPTEN_KEEPALIVE void wclap_ui_clipboard (const char* utf8)
{
    juce::webclap::setClipboardText (juce::String::fromUTF8 (utf8));
}

/** A protocol frame from the DSP side (relayed by the host). */
EMSCRIPTEN_KEEPALIVE void wclap_ui_receive (const uint8_t* data, int size)
{
    if (app != nullptr)
        app->bridge->receive (data, (size_t) size);
}

/** Parameter list as JSON, for test hosts that have no DSP module to ask. Not part of the protocol. */
EMSCRIPTEN_KEEPALIVE const char* wclap_ui_describe()
{
    static std::string json;

    if (app == nullptr)
        return "[]";

    juce::Array<juce::var> list;

    for (auto* parameter : app->processor->getParameters())
    {
        auto* object = new juce::DynamicObject();
        object->setProperty ("id", (juce::int64) juce::webclap::ProcessorBridge::clapIdFor (*parameter));
        object->setProperty ("name", parameter->getName (64));
        object->setProperty ("value", parameter->getValue());
        object->setProperty ("text", parameter->getCurrentValueAsText());
        list.add (juce::var (object));
    }

    json = juce::JSON::toString (juce::var (list), true).toStdString();
    return json.c_str();
}

/** Display text for a normalised value, for the same test hosts. */
EMSCRIPTEN_KEEPALIVE const char* wclap_ui_value_text (uint32_t clapId, double value)
{
    static std::string text;

    if (app == nullptr)
        return "";

    if (auto* parameter = app->bridge->findParameter (clapId))
        text = parameter->getText ((float) value, 32).toStdString();
    else
        text.clear();

    return text.c_str();
}
}
