/*
    Surge XT's own frames between the editor and the module (circuit-forge's protocol.h, firstPluginType and up).
    Parameters, macros, notes and whole states take the kit's frames. A state restarts what sounds, so the edits a
    player makes while listening travel on their own:

        routings   UI -> DSP  every modulation routing: RoutingFrame each
        flags      UI -> DSP  what a parameter has beside its value (tempo sync, extended range...): FlagsFrame each
        stepSeq    UI -> DSP  i32 scene, i32 lfo, StepSequencerStorage
        mseg       UI -> DSP  i32 scene, i32 lfo, MSEGStorage
        formula    UI -> DSP  i32 scene, i32 lfo, UTF-8 text
        fxDisable  UI -> DSP  i32 the effect slots switched off (the parameter's range is too large for a float)
        learn      UI -> DSP  i32 parameter by CC, i32 macro by CC, i32 parameter by note: what MIDI learn waits for
        scope      UI -> DSP  i32 whether the oscilloscope is open and wants audio
        zoom       both       i32 percent. UI -> DSP when it changes, and 0 to ask for the one kept. DSP -> UI: -1 for none
        meters     DSP -> UI  MetersFrame, 30 times a second
        audio      DSP -> UI  f32 left..., f32 right...: the output since the last one, while the oscilloscope is open
        settings   UI -> DSP  SettingsFrame: the menu's settings of the engine that no state contains
        controlled DSP -> UI  what MIDI controllers moved: ControlledFrame each

    Parts from open-webclap's ports/surge-xt/surge_frames.h (MIT, LICENSE-open-webclap).
*/

#ifndef SURGE_WCLAP_SURGE_FRAMES_H
#define SURGE_WCLAP_SURGE_FRAMES_H

#include "SurgeSynthProcessor.h"

#include <wclap_juce/protocol.h>

#include <type_traits>

namespace surge_wclap
{
enum Frame : juce::webclap::protocol::uint8
{
    routings = juce::webclap::protocol::firstPluginType,
    flags,
    stepSeq,
    mseg,
    formula,
    fxDisable,
    learn,
    scope,
    zoom,
    meters,
    audio,
    controlled,
    settings
};

struct RoutingFrame
{
    int32_t list; // 0 global, 1 + 2 * scene for its scene routings, 2 + 2 * scene for its voice routings
    ModulationRouting routing;
};

struct FlagsFrame
{
    int32_t id;
    int32_t bits;
    int32_t portaCurve, deformType;

    bool operator== (const FlagsFrame&) const = default;
};

struct LearnFrame
{
    int32_t parameterFromCC = -1, macroFromCC = -1, parameterFromNote = -1;

    bool operator== (const LearnFrame&) const = default;
};

struct SettingsFrame
{
    int32_t retriggerHeldNotes = -1, softTakeover = -1, smoothing = -1, pitchSmoothing = -1;

    bool operator== (const SettingsFrame&) const = default;
};

struct ControlledFrame
{
    int32_t index; // of the parameter in the patch, or n_total_params + macro
    float value;
};

struct MetersFrame
{
    float vuPeak[8];
    float cpuLevel;
    int32_t voices;
    double tempo;
    int32_t timeSigNumerator, timeSigDenominator;
    int32_t midiUpdates, modWheel, pitchBend, sustain;
    int32_t running; // processing audio, not bypassed
};

static_assert (std::is_trivially_copyable_v<RoutingFrame> && std::is_trivially_copyable_v<StepSequencerStorage>
               && std::is_trivially_copyable_v<MSEGStorage>);

inline FlagsFrame readFlags (const Parameter& p)
{
    return { p.id,
             p.temposync | p.absolute << 1 | p.deactivated << 2 | p.extend_range << 3 | p.porta_constrate << 4
                 | p.porta_gliss << 5 | p.porta_retrigger << 6,
             p.porta_curve, p.deform_type };
}

inline void applyFlags (Parameter& p, const FlagsFrame& f)
{
    p.temposync = (f.bits & 1) != 0;
    p.absolute = (f.bits & 2) != 0;
    p.deactivated = (f.bits & 4) != 0;
    if (p.extend_range != ((f.bits & 8) != 0))
        p.set_extend_range ((f.bits & 8) != 0);
    p.porta_constrate = (f.bits & 16) != 0;
    p.porta_gliss = (f.bits & 32) != 0;
    p.porta_retrigger = (f.bits & 64) != 0;
    p.porta_curve = f.portaCurve;
    p.deform_type = f.deformType;
}

/** The routing lists in the order of RoutingFrame::list. */
constexpr int numRoutingLists = 1 + 2 * n_scenes;

inline std::vector<ModulationRouting>& routingList (SurgePatch& patch, int list)
{
    if (list == 0)
        return patch.modulation_global;
    auto& scene = patch.scene[(list - 1) / 2];
    return (list - 1) % 2 == 0 ? scene.modulation_scene : scene.modulation_voice;
}

/** Surge's processor, which here loads a state at once, on the main thread. Upstream leaves it to the audio thread
    while audio runs, so a state read back right after would be the old one. */
class Processor : public SurgeSynthProcessor
{
public:
    void setStateInformation (const void* data, int size) override
    {
        const MainThreadLock lock (getCallbackLock());
        loadState (data, size);
    }

protected:
    /** The audio thread only tries this lock and plays silence without it. Spins, because a thread that may not block
        (a browser's main thread) can end up here; the audio thread holds it for a block at most. */
    struct MainThreadLock
    {
        explicit MainThreadLock (const juce::CriticalSection& l) : lock (l)
        {
            while (! lock.tryEnter())
                juce::Thread::yield();
        }
        ~MainThreadLock() { lock.exit(); }
        MainThreadLock (const MainThreadLock&) = delete;
        MainThreadLock& operator= (const MainThreadLock&) = delete;

        const juce::CriticalSection& lock;
    };

    void loadState (const void* data, int size)
    {
        if (surge == nullptr)
            return;
        const auto wasActive = surge->audio_processing_active.exchange (false); // else it only queues the state
        SurgeSynthProcessor::setStateInformation (data, size);
        surge->audio_processing_active = wasActive;
    }
};
} // namespace surge_wclap

#endif
