// Surge XT as module.wasm: its processor, compiled with SURGE_HEADLESS (no editor code), wrapped by circuit-forge's
// plugin.cpp. Parts from open-webclap's ports/surge-xt/dsp_main.cpp (MIT, LICENSE-open-webclap).
//
// Everything that allocates (patches, wavetables, oscillator types, effects) loads on the main thread, holding the
// processor's callback lock: the audio thread never waits for it, it plays silence meanwhile. The editor's lighter edits
// (surge_frames.h) are prepared on the main thread and only swapped in on the audio thread.

#include "surge_frames.h"

#include "gui/UndoManager.h"

#include <wclap_juce/plugin.h>

#include <clap/plugin-features.h>
#include <sqlite3.h>

#include <array>
#include <atomic>
#include <cstdio>
#include <cstring>

// The processor owns the editor's undo manager, which never exists here, but its destructor is still referenced.
namespace Surge::GUI
{
struct UndoManagerImpl
{
};
UndoManager::~UndoManager() = default;
} // namespace Surge::GUI

// SQLite without an operating system: the patch database is the editor's business, opening one here fails.
extern "C" int sqlite3_os_init() { return SQLITE_OK; }
extern "C" int sqlite3_os_end() { return SQLITE_OK; }

// What Lua's os and io libraries want and WASI doesn't have. Surge hides both from its scripts.
extern "C" int system (const char*) { return -1; }
extern "C" char* tmpnam (char*) { return nullptr; }
extern "C" FILE* tmpfile() { return nullptr; }

namespace
{
using namespace surge_wclap;

struct Edit
{
    virtual ~Edit() = default;
    virtual void apply (SurgeSynthesizer&) = 0; // audio thread
};

template <typename Function>
struct EditOf final : Edit
{
    explicit EditOf (Function f) : function (std::move (f)) {}
    void apply (SurgeSynthesizer& synth) override { function (synth); }
    Function function;
};

/** One producer, one consumer. Never full: the main thread counts what is on the way. */
class EditQueue
{
public:
    static constexpr size_t capacity = 256;

    void push (Edit* e)
    {
        const auto w = writeIndex.load (std::memory_order_relaxed);
        items[w % capacity] = e;
        writeIndex.store (w + 1, std::memory_order_release);
    }

    Edit* pop()
    {
        const auto r = readIndex.load (std::memory_order_relaxed);
        if (r == writeIndex.load (std::memory_order_acquire))
            return nullptr;
        auto* e = items[r % capacity];
        readIndex.store (r + 1, std::memory_order_release);
        return e;
    }

private:
    std::array<Edit*, capacity> items {};
    std::atomic<size_t> writeIndex { 0 }, readIndex { 0 };
};

class ModuleProcessor final : public Processor
{
public:
    ModuleProcessor()
    {
        if (surge != nullptr)
            surge->loadOutsideProcess = true;
    }

    ~ModuleProcessor() override
    {
        while (auto* e = waiting.pop())
            delete e;
        freeApplied();
    }

    void prepareToPlay (double rate, int maxFrames) override
    {
        Processor::prepareToPlay (rate, maxFrames);
        catchUp(); // the engine starts with its effects queued
    }

    void processBlock (juce::AudioBuffer<float>& buffer, juce::MidiBuffer& midi) override
    {
        applyEdits(); // the wrapper holds the callback lock

        const auto controllers = hasControllers (midi);
        std::array<float, n_customcontrollers> before;
        for (int i = 0; controllers && i < n_customcontrollers; ++i)
            before[(size_t) i] = surge->getMacroParameterTarget01 (i);

        Processor::processBlock (buffer, midi);

        for (int i = 0; controllers && i < n_customcontrollers; ++i)
            if (surge->getMacroParameterTarget01 (i) != before[(size_t) i])
                macrosMoved.fetch_or (1u << i, std::memory_order_relaxed);
    }

    void getStateInformation (juce::MemoryBlock& block) override
    {
        if (numOnTheWay > 0 || needsLoad())
            catchUp();
        Processor::getStateInformation (block);
    }

    void setStateInformation (const void* data, int size) override
    {
        const MainThreadLock lock (getCallbackLock());
        applyEdits();
        loadState (data, size);
    }

    template <typename Function>
    void post (Function f)
    {
        freeApplied();
        if (numOnTheWay == EditQueue::capacity)
            catchUp();
        waiting.push (new EditOf<Function> (std::move (f)));
        ++numOnTheWay;
        lastPost = juce::Time::getMillisecondCounter();
    }

    void runMainThread()
    {
        freeApplied();
        const auto audioStopped = numOnTheWay > 0 && juce::Time::getMillisecondCounter() - lastPost > 200;
        if (needsLoad() || audioStopped)
            catchUp();
    }

    /** The macros a MIDI controller moved since the last call, one bit each. */
    unsigned takeMovedMacros() noexcept { return macrosMoved.exchange (0, std::memory_order_relaxed); }

    bool needsLoad() const noexcept { return surge != nullptr && surge->hasQueuedLoads(); }

private:
    static bool hasControllers (const juce::MidiBuffer& midi) noexcept
    {
        for (const auto event : midi)
            if (event.numBytes > 0 && (event.data[0] & 0xf0) == 0xb0)
                return true;
        return false;
    }

    /** With the callback lock held. */
    void applyEdits()
    {
        while (auto* e = waiting.pop())
        {
            e->apply (*surge);
            applied.push (e);
        }
    }

    void catchUp()
    {
        {
            const MainThreadLock lock (getCallbackLock());
            applyEdits();
            if (needsLoad())
                surge->processAudioThreadOpsWhenAudioEngineUnavailable (true);
        }
        freeApplied();
    }

    void freeApplied()
    {
        while (auto* e = applied.pop())
        {
            delete e;
            --numOnTheWay;
        }
    }

    EditQueue waiting, applied;
    std::atomic<unsigned> macrosMoved { 0 };
    size_t numOnTheWay = 0; // main thread
    juce::uint32 lastPost = 0;
};

template <typename T>
std::vector<T> readAll (const void* payload, size_t size)
{
    std::vector<T> all (size / sizeof (T));
    std::memcpy (all.data(), payload, all.size() * sizeof (T));
    return all;
}

struct SurgePage final : wclap_juce::PageExtension
{
    void receive (juce::AudioProcessor& base, std::uint8_t type, const void* payload, std::size_t size) override
    {
        auto& p = static_cast<ModuleProcessor&> (base);
        if (p.surge == nullptr)
            return;

        juce::webclap::protocol::Reader r (payload, size);
        switch (type)
        {
            case zoom:
            {
                const auto percent = r.get<int32_t>();
                if (percent == 0)
                    zoomRequested = true;
                else if (percent > 0)
                    keptZoom = percent;
                return; // a view setting, not state
            }

            case scope:
                if (r.get<int32_t>() != 0)
                    p.surge->storage.audioOut.subscribe();
                else
                    p.surge->storage.audioOut.unsubscribe();
                return;

            case learn:
            {
                const auto f = r.get<LearnFrame>();
                if (r.ok)
                    p.post ([f] (SurgeSynthesizer& synth)
                            {
                                synth.learn_param_from_cc = f.parameterFromCC;
                                synth.learn_macro_from_cc = f.macroFromCC;
                                synth.learn_param_from_note = f.parameterFromNote;
                            });
                return;
            }

            case settings:
            {
                const auto f = r.get<SettingsFrame>();
                if (r.ok)
                    p.post ([f] (SurgeSynthesizer& synth)
                            {
                                synth.storage.retriggerHeldNotesOnPatchChange = f.retriggerHeldNotes != 0;
                                synth.midiSoftTakeover = f.softTakeover != 0;
                                synth.storage.pitchSmoothingMode = (Modulator::SmoothingMode) f.pitchSmoothing;
                                synth.changeModulatorSmoothing ((Modulator::SmoothingMode) f.smoothing);
                            });
                return;
            }

            case routings: receiveRoutings (p, payload, size); break;
            case flags:    receiveFlags (p, payload, size); break;

            case stepSeq:
            case mseg:
            case formula:
                if (! receiveModulator (p, type, r))
                    return;
                break;

            case fxDisable:
            {
                const auto mask = r.get<int32_t>();
                if (! r.ok)
                    return;
                p.post ([mask] (SurgeSynthesizer& synth)
                        {
                            // As the editor's own switch does: the slots that changed reset once
                            auto& now = synth.storage.getPatch().fx_disable.val.i;
                            synth.fx_suspend_bitmask = now ^ mask;
                            now = mask;
                        });
                break;
            }

            default: return;
        }

        p.updateHostDisplay (juce::AudioProcessor::ChangeDetails().withNonParameterStateChanged (true));
    }

    void update (juce::AudioProcessor& base, const Sender& send) override
    {
        auto& p = static_cast<ModuleProcessor&> (base);

        if (std::exchange (zoomRequested, false))
            send (zoom, &keptZoom, sizeof (keptZoom));
        if (p.surge == nullptr)
            return;

        auto& synth = *p.surge;
        MetersFrame m {};
        std::memcpy (m.vuPeak, synth.vu_peak, sizeof (m.vuPeak));
        m.cpuLevel = synth.cpu_level;
        m.voices = synth.storage.activeVoiceCount;
        m.tempo = synth.time_data.tempo;
        m.timeSigNumerator = synth.time_data.timeSigNumerator;
        m.timeSigDenominator = synth.time_data.timeSigDenominator;
        m.midiUpdates = synth.hasUpdatedMidiCC;
        m.modWheel = synth.modwheelCC;
        m.pitchBend = synth.pitchbendMIDIVal;
        m.sustain = synth.sustainpedalCC;
        m.running = synth.audio_processing_active;
        send (meters, &m, sizeof (m));

        // Upstream's editor empties this queue itself
        ControlledFrame moved[std::extent_v<decltype (SurgeSynthesizer::refresh_ctrl_queue)> + n_customcontrollers];
        size_t numMoved = 0;
        for (size_t i = 0; i < std::size (synth.refresh_ctrl_queue); ++i)
            if (const auto index = std::exchange (synth.refresh_ctrl_queue[i], -1); index >= 0)
                moved[numMoved++] = { index, synth.refresh_ctrl_queue_value[i] };
        const auto macros = p.takeMovedMacros();
        for (int i = 0; i < n_customcontrollers; ++i)
            if ((macros & 1u << i) != 0)
                moved[numMoved++] = { n_total_params + i, synth.getMacroParameterTarget01 (i) };
        if (numMoved > 0)
            send (controlled, moved, numMoved * sizeof (moved[0]));

        if (synth.storage.audioOut.subscribed())
        {
            auto [left, right] = synth.storage.audioOut.popall();
            if (! left.empty())
            {
                left.insert (left.end(), right.begin(), right.end());
                send (audio, left.data(), left.size() * sizeof (float));
            }
        }
    }

    void runMainThread (juce::AudioProcessor& p) override { static_cast<ModuleProcessor&> (p).runMainThread(); }
    bool needsMainThread (juce::AudioProcessor& p) const noexcept override { return static_cast<ModuleProcessor&> (p).needsLoad(); }

private:
    static void receiveRoutings (ModuleProcessor& p, const void* payload, size_t size)
    {
        std::array<std::vector<ModulationRouting>, numRoutingLists> lists;
        for (const auto& f : readAll<RoutingFrame> (payload, size))
            if (f.list >= 0 && f.list < numRoutingLists && f.routing.source_id >= 0 && f.routing.source_id < n_modsources
                && f.routing.destination_id >= 0
                && f.routing.destination_id < (f.list == 0 ? n_global_params : n_scene_params))
                lists[(size_t) f.list].push_back (f.routing);

        p.post ([lists = std::move (lists)] (SurgeSynthesizer& synth) mutable
                {
                    for (int i = 0; i < numRoutingLists; ++i)
                        routingList (synth.storage.getPatch(), i).swap (lists[(size_t) i]);
                    synth.storage.getPatch().isDirty = true;
                });
    }

    static void receiveFlags (ModuleProcessor& p, const void* payload, size_t size)
    {
        p.post ([all = readAll<FlagsFrame> (payload, size)] (SurgeSynthesizer& synth)
                {
                    auto& patch = synth.storage.getPatch();
                    for (const auto& f : all)
                        if (f.id >= 0 && f.id < (int) patch.param_ptr.size() && patch.param_ptr[(size_t) f.id] != nullptr)
                            applyFlags (*patch.param_ptr[(size_t) f.id], f);
                    patch.isDirty = true;
                });
    }

    static bool receiveModulator (ModuleProcessor& p, std::uint8_t type, juce::webclap::protocol::Reader& r)
    {
        const auto scene = r.get<int32_t>(), lfo = r.get<int32_t>();
        if (! r.ok || scene < 0 || scene >= n_scenes || lfo < 0 || lfo >= n_lfos)
            return false;

        if (type == stepSeq)
        {
            const auto steps = r.get<StepSequencerStorage>();
            if (r.ok)
                p.post ([=] (SurgeSynthesizer& synth) { synth.storage.getPatch().stepsequences[scene][lfo] = steps; });
        }
        else if (type == mseg)
        {
            const auto segments = r.get<MSEGStorage>();
            if (r.ok)
                p.post ([=] (SurgeSynthesizer& synth) { synth.storage.getPatch().msegs[scene][lfo] = segments; });
        }
        else
        {
            FormulaModulatorStorage f;
            f.setFormula (std::string (reinterpret_cast<const char*> (r.p), (size_t) (r.end - r.p)));
            p.post ([scene, lfo, f = std::move (f)] (SurgeSynthesizer& synth) mutable
                    {
                        auto& target = synth.storage.getPatch().formulamods[scene][lfo];
                        target.formulaString.swap (f.formulaString);
                        std::swap (target.formulaHash, f.formulaHash);
                    });
        }
        return r.ok;
    }

    int32_t keptZoom = -1;
    bool zoomRequested = false;
};
} // namespace

juce::AudioProcessor* JUCE_CALLTYPE createPluginFilter() { return new ModuleProcessor(); }

std::unique_ptr<wclap_juce::PageExtension> wclap_juce::createPageExtension() { return std::make_unique<SurgePage>(); }

const wclap_juce::PluginInfo& wclap_juce::getPluginInfo()
{
    static const char* const features[] = { CLAP_PLUGIN_FEATURE_INSTRUMENT, CLAP_PLUGIN_FEATURE_SYNTHESIZER,
                                            CLAP_PLUGIN_FEATURE_STEREO, "hybrid", nullptr };

    static const PluginInfo info {
        "org.surge-synth-team.surge-xt", // the id of Surge XT's own CLAP
        "Surge XT",
        "Surge Synth Team",
        "https://surge-synthesizer.github.io/",
        JucePlugin_VersionString,
        "Hybrid synthesizer",
        features,
        "/ui/index.html",
        913, // the editor at 100 %
        569
    };

    return info;
}
