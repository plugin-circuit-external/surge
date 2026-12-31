# Surge XT 1.4.0 as a WCLAP

The synth, from tag `v1.4.0` (`93d4e2b`). The separate effects plugin isn't ported. GPL-3.0 like Surge XT; parts of
this folder come from open-webclap (MIT, `LICENSE-open-webclap`), named at the top of each file.

Build and check from `circuit-forge/`: `scripts/build-port.sh ../surge`, then
`scripts/check-port.sh build/bundles/surge.wclap`.

## Works

Tried by hand in the kit's test host (Chromium), besides what the check covers:

- Factory patches (menu, next/previous), wavetables, oscillator types, effects and their presets, switching a slot off
- Modulation routings while a note sounds, tempo sync, MSEG editor, formula as an LFO shape, undo
- Macros and parameters by MIDI controller, MIDI learn, MPE switch, on-screen keyboard
- Meters, voice count, oscilloscope, zoom, closing and reopening the editor, state save and load
- Patch search: finds patches; the first use reads every factory patch (see below)

## Differences from the desktop plugin

- **Changes that reload the patch cut the sound.** Patches, wavetables, oscillator and effect types, MPE and every other
  edit without its own message in `surge_frames.h` reach the module as a whole state. Loading one is a short silence
  instead of Surge's fade. Held notes stop unless "Retrigger Held Notes on Patch Load" is on (Surge's own default: off).
  That setting, soft takeover and the smoothing modes start at Surge's defaults whenever the editor opens.
- **Files are not kept.** Saved patches, skins, settings and favourites live in the editor's memory until it closes. The
  patch itself is in the host's state.
- **Third-party patches, wavetables and impulses are left out** (430 MB). `-DSURGE_WCLAP_THIRD_PARTY=ON` includes them;
  that build is untested.
- **As in the original:** some settings sound without a key or go on after it, at about -50 dBFS in one of six random patches. Surge XT
  1.3.4 does the same with the same patch.
- **No OSC, no MTS-ESP.** Their menus are there, OSC can't be started.
- **Lua is plain Lua 5.2.4**, Surge's own fallback, not LuaJIT, in both halves.
- The first patch search downloads and indexes every factory patch, one per frame, and shows a countdown.
- Which overlays are open is only saved together with another change that sends the whole state.
- The host isn't told about parameters moved by a learned controller. The desktop plugin doesn't tell it either.
- The module prints "User directory is non-writable" once when it starts: it has no file system. Harmless.
- The voice list and Lua formulas allocate on the audio thread, as upstream. This port adds no allocation there.

## Not tested

A real Safari or a real DAW, step sequencer and formula *edits* (their messages are written, only the MSEG one was
seen), tuning files, wavetable scripts, filter analysis, audio input, user patches, screen readers, CPU load of large
patches, and parameter ids against a native build (no parameter definition was changed).

Playwright's WebKit captures the editor's canvas as black, for other ports too. The canvas inside the worker was read
instead, and is correct.

## Changed in Surge's sources

| File | Why |
| --- | --- |
| `common/SurgeSynthesizer.{h,cpp}` | `loadOutsideProcess`: the module loads patches, wavetables and effects on the main thread |
| `common/Parameter.h` | `~ParameterIDCounter` frees its list in a loop: the recursion was too deep for a WebKit worker |
| `common/PatchDB.{h,cpp}`, `common/dsp/WtGenService.cpp`, `surge-xt/gui/overlays/{FilterAnalysis,Oscilloscope}.cpp` | `SURGE_NO_THREADS`: the editor has no threads |
| `surge-xt/SurgeSynthProcessor.cpp` | `SURGE_HEADLESS`: no editor code in the module |
| `surge-xt/osc/OpenSoundControl.cpp` | OSC input reports failure in WebAssembly |
| `platform/juce/JuceAPICope.h` | `SURGE_STOCK_JUCE`: builds without the functions of Surge's JUCE fork |
| `common/SurgeStorage.cpp`, `common/WellFormedUTF8.h` | The check of UTF-8 text, see below |
| `common/globals.h`, `surge-xt/gui/SurgeGUIEditor.cpp`, `surge-xt/gui/SurgeJUCELookAndFeel.cpp` | Small guards for the compiler and missing modules |

tuning-library reads the lines of tuning files with a function from a gist without a licence. It isn't in the bundle:
`shim/getline.h` is written anew, and `CMakeLists.txt` puts it into a copy of the library.

`common/WellFormedUTF8.h` is written anew from a specification, instead of the check of UTF-8 text that came from a web page without a
licence. It also refuses overlong forms, surrogates and numbers above U+10FFFF, which the original let through.

No sound, parameter, id or state format was changed.
