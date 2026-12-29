# SpatialCore Integration Guide

How to build a new Spatial Media Library plugin using SpatialCore.

## Prerequisites

- JUCE 9.0.0 (C++17)
- CMake 3.22+
- A C++17 compiler (Clang on macOS, MSVC on Windows)

## Step 1: Create Your Plugin Repository

```bash
mkdir OpenSpatialYourEffect
cd OpenSpatialYourEffect
git init
```

## Step 2: Add SpatialCore and JUCE as Submodules

```bash
git submodule add https://github.com/AndrewRahman/SpatialCore.git SpatialCore
git submodule add https://github.com/juce-framework/JUCE.git JUCE
git submodule update --init --recursive   # SpatialCore's HRTF .sofa are Git-LFS
```

> **Remote topology.** `AndrewRahman/SpatialCore` is the deliberate development remote and the
> URL to use today. `Spatial-Media-Lab/SpatialCore` is the post-proof destination: SpatialCore,
> OpenSpatialDelay-on-SpatialCore, and OpenSpatialPanner move to the organisation together once
> the pipeline is proven, so the migration is gated on proof rather than on a date. The
> organisation URL does not resolve yet — do not substitute it.

## Step 3: CMakeLists.txt

```cmake
cmake_minimum_required(VERSION 3.22)
project(OpenSpatialYourEffect VERSION 0.1.0)

# Add JUCE and SpatialCore
add_subdirectory(JUCE)
add_subdirectory(SpatialCore)

# Create plugin target
juce_add_plugin(OpenSpatialYourEffect
    COMPANY_NAME "Spatial Media Lab"
    PLUGIN_MANUFACTURER_CODE SMLb
    PLUGIN_CODE YrFx
    FORMATS VST3 AU
    PRODUCT_NAME "OpenSpatialYourEffect"
    IS_SYNTH FALSE          # TRUE for instruments (synth, sampler)
    NEEDS_MIDI_INPUT FALSE  # TRUE for instruments
)

# Link SpatialCore (DSP) and SpatialCoreUI (shared spatial map + look-and-feel).
# Both targets are defined by add_subdirectory(SpatialCore). Drop SpatialCoreUI
# only if your plugin builds its entire UI from scratch (Step 5 uses it).
target_link_libraries(OpenSpatialYourEffect PRIVATE SpatialCore SpatialCoreUI)

# Source files
target_sources(OpenSpatialYourEffect PRIVATE
    Source/PluginProcessor.cpp
    Source/PluginEditor.cpp
)
```

Five notes on this block:

- **SpatialCore's tests stay out of your build.** `SPATIALCORE_BUILD_TESTS` defaults to ON only when SpatialCore is the top-level project. Set `-DSPATIALCORE_BUILD_TESTS=ON` if you want them built inside yours.
- **If your project fetches libmysofa v1.3.2 itself** (as OpenSpatialDelay does, and SpatialCore then skips its own v1.3.5 fetch because the `mysofa-static` target already exists), configure with `-DCMAKE_POLICY_VERSION_MINIMUM=3.5` under CMake 4. SpatialCore sets that policy only after your own fetch has already run, so it cannot rescue it.
- **Apply `-ffast-math` only to your own targets,** never globally before `add_subdirectory(SpatialCore)`. SpatialCore's non-finite guards are `std::isfinite` tests that fast-math folds away, so `FloatSemanticsGuard.h` stops the build with an error on purpose.
- **On Apple, SpatialCore's own `CMakeLists.txt` sets `CMAKE_OSX_ARCHITECTURES` to `arm64` and `CMAKE_OSX_DEPLOYMENT_TARGET` to `12.0` in its own scope** and writes `CMAKE_POLICY_VERSION_MINIMUM` (3.5) into the cache. A consumer that builds a universal binary must expect an arm64-only SpatialCore today (OpenSpatialDelay builds arm64 itself, so it is not affected).
- **On Windows, supply zlib yourself.** Windows has no system zlib. SpatialCore links `ZLIB::ZLIB` and libmysofa v1.3.5's MSVC branch only runs a `nuget install zlib` that finds no package today. CI's working recipe is the vcpkg package `zlib:x64-windows-static-md`, `ZLIB_INCLUDE_DIR` and `ZLIB_LIBRARY` pointing at the static library (named `zs.lib`, which CMake's FindZLIB does not search), and the include folder on the C compiler's command line (see the `windows-build` job in `.github/workflows/ci.yml`).

## Step 4: PluginProcessor — Using SpatialCore

Your processor integrates SpatialCore by:
1. **Keeping** all spatial parameters (outputFormat, algorithm, hrtfProfile, per-object azimuth/elevation/distance)
2. **Adding** your effect-specific parameters (delay time, filter cutoff, etc.)
3. **Implementing** your DSP in processBlock, calling SpatialCore for spatialization

### Minimal Example

```cpp
#include <SpatialCore/SpatialCore.h>

class YourProcessor : public juce::AudioProcessor {
public:
    // SpatialCore components (from framework)
    spatialcore::BinauralRenderer binauralRenderer;
    spatialcore::SpatializationAlgorithm* algorithms[8];
    // HRTF profiles: no HRTFDatabase or renderer glue of your own. See "HRTF profiles" below.

    // Your effect-specific DSP
    // ... (delay lines, filters, grain engines, etc.)

    void processBlock(juce::AudioBuffer<float>& buffer, juce::MidiBuffer& midi) override {
        // 1. Your effect-specific DSP per object
        for (int obj = 0; obj < numEnabledObjects; ++obj) {
            float monoSample = yourEffectProcess(obj);  // YOUR DSP

            // 2. Get object position from parameters
            spatialcore::SourcePosition pos = {
                azimuthRad[obj], elevationRad[obj], distance[obj]
            };

            // 3. SpatialCore spatializes the object
            // (binaural HRTF, surround gains, or Ambisonics encoding)
            spatialize(obj, monoSample, pos);  // SPATIALCORE
        }

        // 4. Mix dry/wet and output
        mixOutput(buffer);
    }
};
```

> **The real render entry point is `spatialcore::RenderEngine`.** The snippet above is
> conceptual — in practice you do NOT hand-roll `spatialize()` or dispatch render paths
> yourself. `RenderEngine` (`#include <SpatialCore/SpatialCore.h>`, header
> `Engine/RenderEngine.h`) owns all five render paths (direct-binaural HRTF, simple
> binaural, stereo variants, Ambisonics, discrete surround) and the glitch-free
> three-slot layout handoff (`TripleBufferIndex`: the audio thread's layout slot is
> never written, so back-to-back `setOutputFormat()` calls are safe). Call `engine.prepare(sampleRate, maxBlock)` and
> `engine.setOutputFormat(fmt)` in `prepareToPlay`; then per block fill a `RenderSources`
> (the per-object mono signals produced by YOUR effect DSP) plus a `RenderBlockContext`
> (per-block format/layout snapshot) and call `engine.renderBlock(sources, ctx, buffer)`.
> Set `ctx.engineDerivesDispatch = true` (with `ctx.engineComputesGains = true`) instead of
> deriving `isBinaural` / `isStereoVariant` / `isAmbiOutput` / `activeFormat` / `ambiOrder`
> from your own format state: the engine then takes all five from the same per-block
> layout snapshot it renders, so a format switch landing mid-block cannot tear them
> apart (SC-16). Call `setOutputFormat()` from the message thread only, and treat
> `getActiveLayout()` / `getActiveOutputFormat()` as the writer-thread view, not for the
> audio thread: a call from the render thread while another thread is the writer is
> counted (`getWriterViewOnRenderThreadCount()`) and asserts in debug builds. Audio-thread
> code that needs the layout (for example to choose an output channel map) calls
> `engine.getBlockLayout()` after `renderBlock()` (SC-17): it returns the snapshot that
> block rendered with and never acquires a newer one. **Migration:** a consumer that calls
> `getActiveLayout()` from `processBlock()` (OpenSpatialDelay does) must switch to
> `getBlockLayout()` before bumping its SpatialCore pin past `ab60c25`.
> Set `ctx.engineFadesFormatSwitch = true` (SC-20) to make a format switch click-free. The
> block that first sees a newly published layout renders the layout the engine already
> holds, faded to zero, and the next block takes the new layout and fades it in from zero
> with its gain interpolation starting at its own targets. The new format is heard one
> block later and a switch costs a two-block dip (about 21 ms at 512 samples / 48 kHz);
> several `setOutputFormat()` calls between two blocks give one fade-out and one fade-in of
> the last format, and the first block after `prepare()` never fades. `getBlockLayout()`
> reports the layout the block actually rendered, so a channel map chosen from it stays
> paired with the samples (it is the held layout during the fade-out block). It is wait-free
> and allocation-free and is opt-in: with the flag false nothing changes. Do not republish
> the format that is already active, since every publish costs a dip.
> Choose the speaker algorithm with `engine.setAlgorithmIndex (kAlgorithmIndex...)` (SC-18),
> from any non-audio thread: the index map is OpenSpatialDelay's 12-entry saved-preset map
> (0 Ambisonics, 1 Constant Power, 2 DBAP, 3 KNN, 4 MDAP, 5 VBAP, 6 VBIP, 7..11 the stereo
> modes), the default is VBAP, and `renderBlock()` reads it once per block when
> `engineComputesGains` is set. With `engineComputesGains` set, the engine also computes the
> Stereo format's gains (`objGainL`, `objGainR`, `stereoMode`) for indices 7..11 (Equal Power,
> Stereo VBAP, XY Pair, MS Encode, Blumlein) scaled by the block's distance gain (SC-18 part 2);
> with the flag false you still supply them yourself.
> See `include/SpatialCore/Engine/RenderEngine.h` for the exact struct and signature.

### Set these flags

For a new plugin, or one migrating onto `RenderEngine`, this is the whole set. On every block's `RenderBlockContext`:

```cpp
ctx.sampleRate             = currentSampleRate;
ctx.engineComputesGains    = true;   // gains for every path, from the object positions
ctx.engineDerivesDispatch  = true;   // format, binaural/stereo/Ambisonics flags and order, from the engine's own layout
ctx.engineSelectsHRTF      = true;   // the engine picks Simple or HRTF itself, and blends them during a switch
ctx.engineFadesFormatSwitch = true;  // a format switch fades out and in instead of clicking
ctx.engineComputesDistance = true;   // distance gain from the object's distance and its chosen curve
```

Then, outside the audio thread, call `engine.setHRTFProfile (n)` to change the HRTF profile and `engine.setAlgorithmIndex (kAlgorithmIndex...)` to change the speaker algorithm. On the audio thread, read `engine.getBlockLayout()` after `renderBlock()` to choose the output channel map. What each one buys you:

- `engineComputesGains`: you do not compute or supply any gain array (`objChannelGains`, `objGains`, and on the stereo variants `objGainL`, `objGainR` and `stereoMode`).
- `engineDerivesDispatch`: the dispatch fields and the layout come from one snapshot per block, so a format switch landing mid-block cannot tear them apart (SC-16).
- `engineSelectsHRTF` with `setHRTFProfile`: a profile switch, including Simple to HRTF and back, is click-free (D-15).
- `engineFadesFormatSwitch`: an output-format switch is click-free (SC-20).
- `engineComputesDistance`: you do not compute or supply `distGainPerSample`, and each object can use its own distance curve (see "Distance curves" below).
- `getBlockLayout()`: the channel map you choose is the one of the layout the block really rendered, so it stays paired with the samples (SC-17).

**Optional: air absorption.** `ctx.engineAppliesAirAbsorption = true` (SpatialCore#5) makes each object lose high frequencies as it moves away. It changes the sound rather than the wiring, so it belongs behind a user control, not in the set above.

- It reads `objects[t].distance`, the library's normalised 0..1 distance (not metres), and works on every output format. It does not change the distance gain: that still comes from `engineComputesDistance`, or from your own `distGainPerSample`.
- The low-pass sits at 16.5 kHz at distance 0.25, 9.2 kHz at 0.5, 3.5 kHz at 0.75 and 901 Hz at 1, and stops at 500 Hz. This is OpenSpatialDelay's curve and filter. The one difference is that distance 0 is exactly transparent here, with a gentler rolloff up to a distance of about 0.27, where OpenSpatialDelay keeps a 20 kHz low-pass.
- The engine filters a copy: your mono buffers are only read. Do not also filter them yourself, or the loss is applied twice.
- Moving an object, and switching the flag on or off between blocks, glides without a click. After the flag goes off the filters open over about 0.25 s, and then the stage stops.
- If the host sends a block longer than the size you gave `prepare()`, the engine renders it in pieces while the stage runs. On every path except direct HRTF, that block's gain and position ramps then finish within the first piece instead of spanning the whole block (the `engineComputesDistance` ramp still spans the whole block on Ambisonics and discrete surround). A renderer crossfade keeps its normal length.
- A plugin that never sets it renders byte for byte as before.

**Choose one mode for gains.** Either (A) the engine computes them (`engineComputesGains = true`, recommended), or (B) you supply them yourself on every block, for every active object, in the array of the path you render: `objChannelGains` for discrete surround, `objGains` for the Simple binaural path, and `objGainL`, `objGainR` and `stereoMode` for the stereo variants. Every flag above defaults to `false`, so a plugin that sets none of them renders exactly as it did before.

**If you choose (B),** a block on which every active object's gains on the rendered path are exactly zero is counted by `engine.getUnsuppliedGainsBlockCount()`, and the first one asserts in a Debug build. In Release it is only counted and plays what you supplied, which is silence: the engine never fills gains in for you. The direct-binaural HRTF path, the Ambisonics formats and a block with no active object are never counted. Assert in your plugin's own tests that the count is 0 after you render your real configurations; that is how the mistake behind SpatialCore#14 (gains neither computed nor supplied, so silence) gets caught.

The worked example of this whole set is `examples/harness/src/HarnessPlugin.cpp`, with a short comment on why each call is there. It sets the five flags above and also `engineAppliesAirAbsorption`, to exercise it. `examples/harness/` builds in CI in a manual run (CI has only a `workflow_dispatch` trigger since PR #46, 2026-10-25), from a real submodule of the GitHub remote.

### Distance and metres

Distance is always the normalised value 0..1: 0 at the listener, 1 at the edge of the map (SpatialCore#16). For doppler and for the map's ring labels, 1.0 means 10 m, so the rings read 2.5 m, 5 m, 7.5 m and 10 m. Convert with `spatialcore::distanceToMetres (distance)` wherever you show metres, and keep your parameter 0..1. The attenuation curves and air absorption are functions of the 0..1 value, not of metres, so they do not follow the physical laws for a 10 m path.

### Distance curves

With `ctx.engineComputesDistance = true` the engine turns each object's distance into its gain (DIST-01, SpatialCore#4). Pick the curve per object, on any block:

```cpp
sources.distanceCurve[t] = spatialcore::DistanceCurve::Exponential;   // default: Inverse
```

`r = max (0.1, 4 * distance + 0.25)`, where `distance` is `ObjectState::distance` (0 at the listener, 1 at the edge of the map). Every curve is 0 dB at distance 0.1875.

| `DistanceCurve` | Saved value | Gain | Distance 0 | 0.5 | 1 |
|---|---|---|---|---|---|
| `Inverse` (default) | 0 | `1 / r` | +12.0 dB | -7.0 dB | -12.6 dB |
| `InverseSquare` | 1 | `min (4, 1 / r^2)` | +12.0 dB | -14.1 dB | -25.1 dB |
| `Linear` | 2 | `max (0, (4.25 - r) / 3.25)` | +1.8 dB | -4.2 dB | silent |
| `Exponential` | 3 | `2^(1 - r)` | +4.5 dB | -7.5 dB | -19.6 dB |

- `Inverse` is `distanceAttenuation()`, the law the library has always used, bit for bit.
- While the flag stays on, the gain ramps linearly across the block from the previous block's value, so a moving object or a curve switch does not click.
- Set the flag once and do not toggle it during playback. On the HRTF, Ambisonics and discrete-surround paths the first block with the flag starts at the curve's own gain, so the level can step within one sample if the gain you were supplying differs from it. (Simple binaural and the stereo variants ramp from the last gains they rendered, also after `prepare()`.)
- Set it together with `engineComputesGains`. On the Simple binaural and stereo-variant paths the gain arrays carry the distance, so arrays you supply yourself are used as they are and the curve has no effect there. One exception: `engineSelectsHRTF` on its own already makes the engine fill `objGains`, so on a binaural block the curve does apply.
- `distGainPerSample` is ignored while the flag is on and may stay null. With the flag off (the default) nothing changes and `distanceCurve` is not read.
- The saved values are never renumbered, so you can store them in your sessions. A value outside the enum renders as `Inverse`.
- To draw a curve or show a level, call `distanceCurveGain (curve, distance)`. It is pure and never returns a non-finite gain (NaN or infinity gives 0).

### Doppler

`DopplerVelocity` turns an object's motion into semitones, and `DopplerResampler` applies them to its audio (SpatialCore#17). Both run in your plugin, on the audio thread, before `renderBlock`: the engine renders the buffers you hand it and has no doppler of its own.

```cpp
spatialcore::DopplerVelocity  velocity;
spatialcore::DopplerResampler resampler;

// prepareToPlay
resampler.prepare (sampleRate, maxBlock);
for (int obj = 0; obj < numObjects; ++obj)
    velocity.reset (obj, azRad[obj], elRad[obj], distance[obj]);   // each object's current position
setLatencySamples (resampler.getLatencySamples());   // plus your own latency

// processBlock, for every object, before engine.renderBlock (sources, ctx, ...)
velocity.update (obj, azRad[obj], elRad[obj], distance[obj], dopplerAmount, (float) numSamples / (float) sampleRate);
velocity.smooth (obj);
resampler.process (obj, mono[obj], mono[obj], numSamples, velocity.getSmoothedSemitones (obj));
sources.monoBuffers[obj] = mono[obj];
```

- **Start each object at its own position.** `velocity.resetAll()` puts every object at azimuth 0, elevation 0, distance 0.5, so the first `update` sees a jump from there to the real position. In a test that gave a 0.14 semitone blip and left the delay up to 71 samples off for 1.9 s. Call `velocity.reset (obj, ...)` with the current position instead, as above.
- **It is a moving delay,** the same law as OpenSpatialDelay's doppler: the delay changes by `1 - 2^(semitones / 12)` samples per sample, and the semitones move in a straight line across each block.
- **Latency is fixed** at 40 ms plus 12 samples (1932 samples at 48 kHz). With 0 semitones a resting object comes out as a bit-exact copy that late. Run every object through the stage, with `dopplerAmount` 0 for the ones without doppler, and delay any dry path to match. Do not switch the stage in and out while audio plays, because that moves the object by 40 ms.
- **Movement leads the sound by about 40 ms.** After the host compensates the latency, a new position or shift is applied to audio that entered the stage 40 ms earlier, so automated movement runs about 40 ms ahead of the sound; if you need exact sync, delay the positions by `getLatencySamples()` too.
- **The delay stays bounded.** 40 ms each way covers the sound travel time over `DopplerVelocity`'s whole range (12.5 m). The delay also glides back to the nominal latency, at most 1.8 cents off pitch, which takes up to 40 s after a long move. When a shift lasts longer than the line can follow, the stage crossfades back to the centre over 10 ms and keeps the pitch. In a 5 minute test with 512-sample blocks at 48 kHz, an orbit at 0.3 turns a second never needed that, one at 1 turn a second needed it twice, and one at 5 turns a second 32 times. These counts hold only for that block size and rate: smaller blocks re-centre more often (64-sample blocks: 4 times at 1 turn a second and 107 times at 5).
- **Quality:** a 24-tap windowed sinc. At a 48 kHz sample rate the measured peak error against an ideal delay of a full-scale sine is -85 dB or better at six frequencies from 100 Hz to 18 kHz, and -37 dB at 20 kHz. Shifting up does not filter first, so content above Nyquist divided by the ratio aliases.
- **Values are contained.** Shifts are clamped to 12 semitones either way, and a non-finite shift means none. Still clamp an OSC `/doppler` amount to your parameter's range before you pass it to `update`.
- **Give `DopplerVelocity` a position that moves on every block.** A position that only changes on a 60 Hz timer looks like short bursts of speed at small block sizes. Smooth it at block rate first, as `examples/demo/DemoComponent.cpp` does.
- **Objects that switch off:** either keep processing them, or call `resampler.reset (obj)` and `velocity.reset (obj, ...)` when they come back.

### Wiring OSC, trajectories and the map into RenderEngine

`examples/demo/DemoComponent.cpp` is the worked example: ADM-OSC in and out, trajectories and the spatial map all driving `RenderEngine`. Build it with `-DSPATIALCORE_BUILD_EXAMPLES=ON` (see the README), and run `SpatialCoreDemo --selftest` to see all three routes reach the renderer. The rules it follows:

- **Control stays on the message thread.** OSC input, the trajectory timer and map drags all run there. The consumer merges OSC updates that carry NaN for an axis they did not send (it keeps the stored value for that axis), then copies each object's position into per-object `std::atomic` values. The audio thread only loads those atomics and calls `renderBlock`. It never reads `ADMOSCReceiver`, `TrajectoryEngine` or the map. The `TrajectoryEngine` getters (`getFinalAz`, `getFinalEl`, `getFinalDist`, `isActive`) are lock-free atomics and safe to call from any thread, but the flow above stays the recommended one: read them on the message thread and copy the values into your own per-object atomics.
- **Let the engine compute gains and dispatch.** Set the flags in "Set these flags" above.
- **Answer position queries.** Override `ADMOSCReceiver::Listener::admPositionQueried` and call `ADMOSCSender::queueReply` from your own state. The reply goes to the sender's configured destination, not to the device that asked, and a reply still queued when you call `connect` or `disconnect` is dropped, so it never reaches a new destination. Tick the sender from a timer of 30 Hz or more; it keeps its own 30 Hz clock.
- **Range-limit parameter values.** `admObjectParamReceived` and `admGlobalParamReceived` deliver finite values, but only x, y and z are clamped. `/doppler`, `/pitch`, `/speed` and every `/osd/global/*` value are unbounded, so clamp them to your parameter's range before use.
- **Set `reverse` yourself.** `TrajectoryEngine::getState` always reports `TrajectoryState::reverse` as false. Set it from your own per-object flag on the state before you pass it to `SpatialMapComponent::setTrajectoryState`, as the demo does.

Security: `ADMOSCReceiver::connect (port)` listens on every network interface and ADM-OSC has no authentication, so any device on the local network can move objects. The receiver type-checks what it accepts, drops non-finite values and clamps positions (parameter values are yours to range-limit, see above), but it cannot tell a friendly sender from another one. Run `oscPortsConflict` before connecting so the plugin does not receive its own output, and tell users to use OSC only on a network they trust.

## Step 5: PluginEditor — Using SpatialCore UI

```cpp
#include <SpatialCore/SpatialCoreUI.h>   // every UI header in one include (D-02)

class YourEditor : public juce::AudioProcessorEditor {
public:
    spatialcore::SMLLookAndFeel smlLookAndFeel;
    spatialcore::SpatialMapComponent spatialMap;

    // Your effect-specific controls
    // ... (knobs, buttons, etc.)

    YourEditor(YourProcessor& p) : AudioProcessorEditor(p) {
        setLookAndFeel(&smlLookAndFeel);
        addAndMakeVisible(spatialMap);
        // Add your controls...
        setSize(820, 580);  // Standard SML plugin size
    }
};
```

The individual headers (`<SpatialCore/UI/SpatialMapComponent.h>`, `<SpatialCore/UI/SMLLookAndFeel.h>` and the others) still work if you prefer to include only what you use.

**Rotate the whole scene (`RotateAllControl`, SpatialCore#6).** The control is a knob; it holds no positions. It reports the way the map does, with a `Listener` and `onDragStarted` / `onDragEnded` around each change, and you apply the angle to your own azimuth parameters. Elevation and distance do not change. Rotate disabled objects too, and rotate the origin of an object that is on a trajectory:

```cpp
spatialcore::RotateAllControl rotateAll { smlLookAndFeel };
spatialcore::SceneRotationGesture gesture;   // <SpatialCore/Core/SceneRotation.h>

rotateAll.onDragStarted = [this] {
    for (int i = 0; i < numObjects; ++i) {
        azimuthParam(i)->beginChangeGesture();
        gesture.capture(i, azimuthParam(i)->get());
    }
};
void sceneRotationChanged(float rotationDeg) override {   // RotateAllControl::Listener
    for (int i = 0; i < numObjects; ++i)
        *azimuthParam(i) = gesture.getAzimuth(i, rotationDeg);
}
rotateAll.onDragEnded = [this] {
    for (int i = 0; i < numObjects; ++i)
        azimuthParam(i)->endChangeGesture();
};
rotateAll.addListener(this);      // editor constructor
rotateAll.removeListener(this);   // editor destructor
```

Always rotate from the captured azimuths, as above. Adding each small step to the current value lets a parameter with a coarse step round every time, and the objects drift apart. Call `setRotation(0)` after loading a preset, because the knob shows only what the user has turned. A call while the user is turning the knob is ignored.

**Show object levels on the map (`ObjectLevelMeter`, SpatialCore#7).** The processor owns the meter, the audio thread feeds it, and the map draws a ring around each object that grows with its level. An object at or below -60 dBFS gets no ring:

```cpp
spatialcore::ObjectLevelMeter levelMeter;             // processor member

levelMeter.prepare(sampleRate);                       // prepareToPlay
levelMeter.process(i, objectBuffer, numSamples);      // processBlock, every object, every block;
                                                      // nullptr for an object that is off
levelMeter.reset();                                   // releaseResources

spatialMap.setLevelMeter(&processor.levelMeter);      // editor constructor
```

`process` and `setLevel` take no lock and allocate nothing. If you already measure a level, store it with `setLevel(i, rms)` instead of calling `process`. Meter the signal you want shown: the object's input shows what is playing, and the signal after distance gain shows what is heard. The map reads the meter when it paints, so repaint it on your UI timer. If a host stops calling `processBlock` without `releaseResources`, the last levels stay on screen. A map with no meter looks as it did before.

**Share one `SMLLookAndFeel` across editors.** An `SMLLookAndFeel` loads its seven typefaces when it is constructed, so a look-and-feel created per editor repeats that work for every open editor window (the per-instance duplication behind `Spatial-Media-Lab/OpenSpatialDelay#131`). Create one, for example as a member of the processor or in a shared pointer, and have each editor call `setLookAndFeel` with it; clear it in the editor's destructor with `setLookAndFeel (nullptr)` before the editor goes away. The spatial map already shares its own JetBrains Mono face set between all maps, so it needs nothing from you (proved by `[ui][multi]`).

## Step 6: Build and Test

```bash
cmake -B build -DCMAKE_BUILD_TYPE=Release
cmake --build build --config Release
```

If your plugin's own CMake defines a post-build copy step, it installs the AU and VST3 to `~/Library/Audio/Plug-Ins/` on macOS. SpatialCore itself is a static library and defines no such step — that belongs to the consumer plugin (see OpenSpatialDelay's `scripts/build_version.sh` for the reference install flow).

## Architecture Pattern

Every SML plugin follows the same architecture:

```
┌─────────────────────────────────────────────┐
│                YOUR PLUGIN                   │
│  ┌────────────────────────────────────────┐  │
│  │  Plugin-Specific DSP (32%)             │  │
│  │  - Your effect engine                  │  │
│  │  - Your parameters                     │  │
│  │  - Your render methods                 │  │
│  └────────────┬───────────────────────────┘  │
│               │ calls                        │
│  ┌────────────▼───────────────────────────┐  │
│  │  SpatialCore (68%)                     │  │
│  │  - 8 spatialization algorithms         │  │
│  │  - HRTF binaural rendering             │  │
│  │  - 23 output formats                   │  │
│  │  - ADM-OSC send/receive                │  │
│  │  - Trajectory engine                   │  │
│  │  - Spatial map UI                      │  │
│  │  - SML LookAndFeel                     │  │
│  └────────────────────────────────────────┘  │
└─────────────────────────────────────────────┘
```

## Ambisonics and panning conventions

What a consumer can rely on when it reads SpatialCore's output. Each statement restates a code
docblock; if the two ever disagree, the code is right and this section is the defect.

### Ambisonics channel convention

From the `evalSH` docblock in `include/SpatialCore/Core/SpatialMath.h`: real spherical harmonics,
ACN channel order (`acn = l*l + l + m`; m > 0 uses cos(m*az), m < 0 uses sin(|m|*az)), SN3D
normalisation (the sum over m of Y_lm^2 is 1 at every order l), no Condon-Shortley phase, angles in
radians, azimuth 0 = front, positive azimuth toward the listener's left (AmbiX +Y; +x in
SpatialCore's internal Cartesian frame, where x = cos(el) sin(az) and y = cos(el) cos(az) is
front), elevation 0 = horizon, positive up. This is the AmbiX convention.

`spatialcore::evalSH` is the single spherical-harmonic evaluator in SpatialCore;
`AmbisonicsCodec::evaluateSH` forwards to it, and both names stay public. Orders 4-6 were corrected
to true SN3D in Phase 2 (22 constants; AndrewRahman/SpatialCore#11), so a consumer decoding 4OA-6OA
output with an AmbiX decoder now gets correct levels. Orders 0-3 did not change.

### Ambisonics output stream

The Ambisonics output formats (1st to 6th order) carry plain AmbiX SN3D: each channel is
`evalSH (acn, az, el)` x the object's signal x the block's distance gain x the tap fade, with the
SH coefficients interpolated linearly across each block. There is no near-field filter and no
max-rE weighting on this stream (SpatialCore#32), so the channel ratios to W do not depend on the
source distance, and a decoder such as IEM's, which applies its own max-rE, applies it once.
max-rE is used only where SpatialCore decodes itself (`AmbisonicsAlgorithm`, the speaker decode).

Behaviour change for an existing consumer: far sources are no longer boosted at low frequency,
orders 1 and above are no longer pre-weighted, and the overall W level is unchanged.
`RenderBlockContext::sampleRate` is no longer read on this path (the field stays for the other
paths). A consumer that decodes the stream itself applies any weighting on its decode side.

### Panning behaviour a consumer can observe

- **VBIP is the textbook law** (Pernaux, Boussard & Jot, DAFx-98): the VBAP gains are raised to
  exponent 1/2 and renormalised to unit power, which aims the energy vector at the source. It is
  wider than VBAP between speakers. It is single-band: the paper's VBIP half (above 700 Hz) applies
  at all frequencies, and dual-band VBAP/VBIP is not planned (AndrewRahman/SpatialCore#20).
- **Below the horizon on height layouts** (no shipped layout has speakers below ear level), VBAP,
  VBIP and MDAP use the ITU-R BS.2127 (EAR) lower-hemisphere construction: a virtual speaker at -30
  degrees under each ear-level speaker plus a virtual nadir, downmixed onto the ear-level speakers
  and power-normalised. Between the horizon and the -30 degree ring each pair of neighbouring
  ear-level speakers is one pan region, as in EAR, so a source keeps exactly the gains its azimuth
  gets at 0 degrees: VBAP on 7.1.4 at azimuth 60 gives 0.7071 / 0.7071 on M+030 / M+090 at every
  elevation from 0 to -30, with no lean toward either speaker. Where neighbouring speakers are far
  apart the region reaches lower (behind the listener on 5.1.x, down to about -59 degrees). Below it
  a source blends to equal gain on the whole ear-level ring at -90 (the nadir at 1/sqrt(n) to each
  of the n ear-level speakers). VBAP's lower-hemisphere gains match PyPI ear 2.1.0, the BS.2127
  reference renderer, to float precision on every shipped height layout, with one deliberate
  exception: on 5.1.4 behind the listener (azimuths beyond 110 degrees either side, between M+110
  and M-110), EAR also feeds the rear height speakers U+135 / U-135, even at and just above the
  horizon; SpatialCore keeps the horizon pan on M+110 / M-110 there, because matching EAR would
  change the sound above the horizon. On a consumer-defined layout whose ear-level ring leaves a
  gap of 179 degrees or more between neighbouring speakers (180 or more, with a 1-degree numerical
  margin; no shipped layout has one, the widest shipped gap is 140 degrees), the first third of the gap stays on the speaker at that edge, the
  middle third pans between the two edge speakers and the last third stays on the other one, so
  every below-horizon direction is still audible. VBAP and VBIP put no gain on an elevated speaker for a source
  at or below -1 degree; MDAP's spread ring can still reach one just below the horizon. Binaural and
  Ambisonics output keep the true negative elevation.
- **3D VBAP picks the minimum-gain-sum triplet** (the tightest enclosing triangle). Above the
  horizon on height layouts, where two triangulations of a coplanar speaker quad tie exactly, float
  rounding decides, so a small azimuth move can jump the gains; this is tracked in
  AndrewRahman/SpatialCore#22 and not fixed. Below the horizon there is no such tie: regular
  triplets are tried first, then the nadir cap, then the pair regions, and regions of one kind meet
  only on shared edges, where they give the same gains. If no triplet encloses a finite direction
  (measured never to happen with the list `RenderEngine` builds), the triplet with the largest
  minimum gain is used, negatives clamped to 0, renormalised; if that clamps to all zeros, the
  nearest speaker gets unity. That path never asserts and is never silent for a non-empty list. A
  consumer calling `computeVBAPGains3D` directly must pass `buildVBAPTripletsForLayout` followed by
  `appendLowerHemisphereTriplets`: the first alone encloses no below-horizon direction, so every
  one of them would take this fallback instead of the EAR construction.

### Non-finite positions

- `RenderEngine::renderBlock` holds the last finite azimuth, elevation and distance per object
  slot (an index into `RenderSources::objects`), field by field, before every render path. The
  held values belong to the slot, not to an object: they update on every block whether or not the
  slot is live, and only the constructor and `prepare()` reset them. A field that has not been
  finite in that slot since the last `prepare()` renders as azimuth 0, elevation 0, distance 0.5.
  A slot reused for a different object whose first update leaves a field non-finite renders that
  field at the slot's last finite value, which may be the previous occupant's, not at the default,
  so send a complete finite position when you assign a slot.
- A consumer that calls `SpatializationAlgorithm::computeGains` directly (as OpenSpatialDelay
  does) bypasses that hold and is protected by the algorithm layer instead: every algorithm returns
  finite gains or silence and never hangs. Every algorithm except DBAP returns silence for a
  non-finite azimuth or elevation (ConstantPower, VBAP, VBIP, MDAP, KNN, Ambisonics and
  DirectBinaural), with one exception: on a flat layout VBAP, VBIP and MDAP pan by azimuth only, so
  a non-finite elevation there is ignored and the source pans normally. DBAP never goes silent and
  always returns unit power: a non-finite azimuth or elevation gives equal gains (1/sqrt(N)) on
  every speaker, and a non-finite distance (NaN, +Inf or -Inf) is treated as 0.5, the
  `SourcePosition` default, so the source still pans by its direction (a finite distance is clamped
  to -1000..1000 so the arithmetic cannot overflow). The 2D VBAP path wraps a
  huge finite azimuth with a bounded `std::remainder` instead of looping.
- These guards live in SpatialCore `.cpp` files, so compiling the consumer with `-ffast-math` does
  not disable them. SpatialCore's own sources must not be compiled with fast-math, and the build
  enforces it: every guarded source includes `src/Core/FloatSemanticsGuard.h`, which stops with
  `#error` under `-ffast-math`, `-ffinite-math-only` or MSVC `/fp:fast`, including when the flag
  arrives through `CMAKE_CXX_FLAGS` or `add_compile_options` before `add_subdirectory(SpatialCore)`.
  Apply fast-math per consumer target (`target_compile_options`), as OpenSpatialDelay does.

## HRTF profiles

SpatialCore carries its own HRTF data and does its own profile switching. A consumer plugin writes
no loader, no file path, no timer and no renderer swap.

**Profile numbers.** They are the numbers a plugin stores in saved sessions, so they never change.

| Profile | Name | What it is |
|---------|------|------------|
| 0 | Simple (Low CPU) | the Woodworth model, no file and no convolution |
| 1 | Immersive | SADIE II D2 |
| 2 | Natural | CIPIC Subject003 |
| 3 | Precise | HUTUBS PP2 |
| 4 | Spatial | Bernschuetz KU100 |
| 5 | Studio Reference | MIT KEMAR large pinna (always embedded) |

**One call.**

```cpp
engine.setHRTFProfile (3);   // message thread; returns at once
```

An engine-owned background worker loads the profile into the renderer the audio thread is not using,
the audio thread picks it up at a block boundary, and the two crossfade (at least 4096 samples, so
also at 32-sample host blocks). The old profile keeps playing until the new one is ready. If several
requests arrive, the latest wins. A request made before the first `prepareToPlay` is held and served
after it. If a request cannot be met (an unknown number, a file that cannot be found) the current
profile keeps playing and nothing is muted.

**Showing the result.** `engine.getHRTFProfileStatus()` is lock-free and safe from any thread; it
returns the requested profile, the active profile, the load state, where the data came from (simple
model, shared folder or built-in) and any problem. Turn it into a line of text for your UI on the
message thread with the free function `spatialcore::describeHRTFProfileStatus (status)`, for example
"profile 3 ready (built-in)" or "profile 9 failed: no such profile". It allocates, so never call it on
the audio thread.

**Let the engine choose the path.** Set `ctx.engineSelectsHRTF = true` together with
`ctx.engineComputesGains = true` in your `RenderBlockContext`. The engine then decides between the
Simple path and the HRTF path from the profile that is actually active and, during a switch between
Simple and an HRTF profile, blends the two, so profile 0 is as click-free as the others. Your own
`useHRTF` is ignored. On a binaural block `engineSelectsHRTF` fills `objGains` for you, but only
`engineComputesGains` fills `objChannelGains` for the non-binaural formats, so set both. Both flags
default to `false`, so an existing plugin renders exactly as before.
Do not mix `setHRTFProfile` with the older `swapActiveRenderer` / `getPrepareRendererIndex` /
`getBinauralRenderer` loading on the same engine; pick one way, and prefer `setHRTFProfile`.

**The older route's thread contract.** The older route stays until the next major version, for plugins that have not moved yet,
and it is watched, not changed. `getPrepareRendererIndex()` and `swapActiveRenderer()` are message-thread only. Load into
`getBinauralRenderer (getPrepareRendererIndex())`, never from the audio thread, then call `swapActiveRenderer()`. Do not start the
next load straight after the swap: `swapActiveRenderer()` changes the active renderer at once, but the old renderer is still the
crossfade source until a block has run. Poll `engine.isPrepareRendererFree()` and load once it is true. It is false from the swap
until a block has completed that saw the swap and, if that block started a crossfade, until the crossfade has ended. It turns true
after one block on a format or path that does not use the HRTF renderers (stereo variants, Ambisonics, surround, the Simple path),
where `isRendererCrossfadeActive()` never turns true, and after the crossfade has ended on the binaural HRTF path. Do not wait on
`isRendererCrossfadeActive()` alone: it reads false between the swap and the first block as well as after the crossfade. If the host is not calling
`processBlock` (transport stopped, plugin suspended) no block can complete, so `isPrepareRendererFree()` stays false; nothing is reading
either renderer then and a load is safe, but the first binaural block after the host resumes crossfades from the renderer you reloaded,
and that is counted. The answer is a snapshot: it cannot stop a format switch to binaural from landing while a load is in flight.
A call that breaks the contract still runs exactly as before, and is counted so you can show it in your own
diagnostics: `engine.getLegacyRouteWrongThreadCount()` counts a `swapActiveRenderer()` or `getPrepareRendererIndex()` call made on the render
thread while another thread is the writer, and `renderer.hrtfDatabase.getMutationWhileInUseCount()` counts a load, unload or
`setProfile` on a renderer the audio thread is using (`isInUseByAudioThread()` reports the mark). A load into the renderer a swap just
replaced, made before the next block, is counted too, but when the block that starts the crossfade from it runs, not when the load
runs (the swap clears that renderer's mark so a stopped host leaves no stale mark); it is not counted if no block ever
crossfades from that renderer. Debug builds also assert on a mutation of a marked renderer.
One `HRTFDatabase` is used by one thread at a time: lookups are `const` but write inside the libmysofa handle.

**Where the data lives.** The five profiles are compiled into SpatialCore (a `SpatialCoreHRTFData`
library linked privately), so there is no install step and no path to set. The CMake option
`SPATIALCORE_EMBED_ALL_HRTF` (default `ON`) embeds all five; `OFF` embeds only profile 5 and is meant
for a future installer that supplies the rest.

**Overriding a built-in.** A file in the system shared folder whose name is exactly a built-in's file
name replaces that built-in at the next switch to that profile, with no restart:

- macOS: `/Library/Application Support/Spatial Media Lab/HRTF/`
- Windows: `%ProgramData%\Spatial Media Lab\HRTF\` (implemented, not yet verified on Windows)

The built-in file names are `sadie_d2_ku100.sofa`, `cipic_subject_003.sofa`, `hutubs_pp2.sofa`,
`bernschuetz_ku100.sofa` and `mit_kemar_large_pinna.sofa`. Any other file in the folder is ignored,
whether the name match is case-sensitive follows the file system, and no per-user folder is looked at.
SpatialCore only reads the folder; it never creates or writes it. A missing folder or file falls back
to the built-in copy silently. A file that is there but unusable (empty, half-copied, a Git LFS stub,
not a SOFA file, larger than 256 MB, or outside the supported shape) falls back to the built-in copy
and the status says "unreadable, used built-in". The supported shape is: a sample rate declared
between 8 kHz and 768 kHz, two receivers (left and right ear), at most 65536 measurement positions,
and an impulse response that, resampled to the host rate, is at most 16384 samples long. These are
not independent: positions x resampled length x 2 may not exceed 134 million floats, so 65536
positions allow an impulse response of at most 1024 samples at the host rate, and a 16384-sample
impulse response allows at most 4096 positions. The shipped profiles are far inside these limits (the
longest impulse response is KEMAR's, 512 samples at its native 44.1 kHz, 558 at 48 kHz and about 2.2k
at 192 kHz; the largest decoded size is about 18 million floats at 192 kHz). A custom file outside them
gets the same "unreadable, used built-in" status; there is no separate message for the reason. Until a
dedicated custom-file feature exists, this is also how to try your own HRTF: name your file like the
profile it should replace.

**Git LFS.** The `.sofa` files in `HRTF/` are Git LFS objects. A checkout without them cannot build:
CMake stops at configure time with "is not a real SOFA/HDF5 file (a Git LFS pointer?). Run: git lfs
pull". SpatialCore's own tests still read the source-tree files through `SPATIALCORE_HRTF_DIR`.

**Test-only methods.** Public methods whose names end in `ForTesting` (`setSharedHRTFFolderForTesting`,
`setLoaderFailureForTesting`, `BinauralRenderer::shrinkScratchForTesting`,
`SpatialMapComponent::getSharedFaceIdentityForTesting` and `getSharedFaceConstructionCountForTesting`)
exist for SpatialCore's own tests. They are public so the class layout does not depend on build
settings, not because a plugin should call them: `shrinkScratchForTesting` in particular makes the
audio path skip calls.

**Threading.** `setHRTFProfile`, `waitForHRTFProfileIdle` and `setSharedHRTFFolderForTesting` are
message-thread only. `getHRTFProfileStatus` is safe from any thread. The audio thread only does atomic
operations (loads, stores, exchanges) for the profile handoff: no lock, no allocation, no file access.
The whole render path, `renderBlock` and everything it reaches, neither allocates nor takes a lock
(proved on macOS, Apple Silicon, by the `[rt]` trap tests and a ThreadSanitizer run; on Linux the suite
runs in CI without the allocation trap, Windows is built and not run, and on both JUCE's fallback FFT
takes a `SpinLock`, see `Binaural/SharedFFTCache.h`; no claim covers a real DAW). A host block longer than the size you passed to `prepare()` is rendered in
full, in pieces of at most the prepared size, with no Debug assertion; `engine.getOversizedBlockCount()`
counts such blocks, so you can show the mismatch in your own diagnostics. If a renderer's scratch buffers
are ever too small for a call (a `prepare()` contract violation), the call is skipped (`renderSourceBuffers` outputs silence for that call and advances no state, `updateSourceHRIR` keeps the
previous HRIR) and `BinauralRenderer::getScratchTooSmallCount()` goes up; nothing is grown on the audio thread.
All of these counters are lock-free and safe to read from any thread. `prepare()` itself may block
while a profile load in flight finishes, and must not overlap `setHRTFProfile` or `renderBlock`.

**Moving an existing plugin over.** Delete your HRTF loading glue and any HRTF BinaryData of your own,
call `setHRTFProfile` from your profile parameter, and set `engineSelectsHRTF` and
`engineComputesGains`. While a plugin still embeds its own copy as well, both sets are linked (about
2 x 58 MB); the plugin's own copy goes when its glue does.

**The Simple profile sounds different.** Profile 0 now applies a position-blended rear head-shadow and
a pinna elevation cue bank before the Woodworth gains, so a source behind, above or below the listener
no longer sounds the same as one in front. Ear-level sources in the front half are unchanged. If your
plugin has regression recordings of the Simple path, expect them to differ for sources outside the
front half at ear level, and say so in your release notes.

**Fades and warm-up are timed in samples, for every consumer.** Two more behaviours changed without any
opt-in flag, and both only lengthen a transition at small block sizes (they never shorten one):

- The renderer crossfade of a profile swap lasts `max (8 blocks, kMinRendererXfadeSamples = 4096)`
  samples, fixed when the fade starts. At blocks of 512 samples and above it is the old 8-block fade;
  at 256 and below it is longer (at least 85 ms at 48 kHz).
- A convolver's HRIR transition is counted in samples from `Binaural/TransitionTiming.h`, never in
  calls (Spatial-Media-Lab/OpenSpatialDelay#234, decided and A/B-tested in OpenSpatialDelay O211/O212;
  it replaces Phase 3's call-counted rule of one warm-up call, then `max (4 calls, 2048 samples)`).
  The inactive slot warms for `max (IR length, kHRIRWarmupMinMs = 5.333 ms)` and then crossfades over
  `kHRIRCrossfadeMs = 21.333 ms` (256 and 1024 samples at 48 kHz) at every call size and sample rate;
  either may begin or end mid-call. The fade gains are correlation-compensated: `a = 1 - t`, `b = t`,
  `g = 1 / sqrt (a^2 + b^2 + 2 rho a b)` with `rho` the zero-lag correlation of the two IRs, so neither
  coherent neighbouring HRIRs (an equal-power fade bumps them +3 dB) nor unrelated ones (a linear fade
  dips them -3 dB) change level mid-fade. `BinauralRenderer` moves the ITD on the same warm-up and
  crossfade window, and its ITD line is 512 samples and carries each ear's onset shift relative to the
  earlier ear (0 for the leading ear), so every bundled profile's rendered onset equals the raw HRIR
  onset.

Steady-state output is unchanged by these two; a recording that captures a profile swap or a moving
source will differ during the transition. Treat the Simple-path change above and these two as one release-note item, and
bump the minor version when you ship them.

**Source-compatibility notes (SpatialCore 0.5.0).** SpatialCore is pre-1.0 (no public release uses it yet; it
becomes 1.0.0 with OpenSpatialDelay 2.0.0), and the project version is now 0.5.0. The realtime-safety
work adds public API (`RenderEngine::getLegacyRouteWrongThreadCount()`, `getOversizedBlockCount()` and `isPrepareRendererFree()`,
`BinauralRenderer::getScratchTooSmallCount()`, `HRTFDatabase::getMutationWhileInUseCount()` and
`isInUseByAudioThread()`), which is a minor-version change. Two things can need a consumer edit, and are
worth a line in your own release notes:

- `TrajectoryEngine`'s final-position members (`finalAz_`, `finalEl_`, `finalDist_`) are now arrays of
  `std::atomic<float>` instead of `float`. Reads through `getFinalAz/El/Dist()` and `isActive()` are
  unchanged and may now be made from any thread. Code that took the address of a member as a `float*`,
  bound a `float&` to one, or `memcpy`'d the arrays does not compile or no longer means the same; use the
  getters.
- `RenderEngine::getPrepareRendererIndex()` and `swapActiveRenderer()` are now out of line (defined in
  `RenderEngine.cpp`), which changes the class layout: rebuild everything that includes `RenderEngine.h`
  together with SpatialCore, as a submodule build does anyway.
- `MAX_SOURCES` is 32 (SC-1, AndrewRahman/SpatialCore#3). `RenderSources`, `RenderBlockContext` and the engine's
  per-object state grew with it, so every consumer rebuilds. The per-sample render loops visit all 32 slots
  (each null-checked, so unused slots cost a branch, not a render). `DopplerVelocity::kMaxObjects` and
  `TrajectoryEngine::kMaxObjects` are now defined as `MAX_SOURCES` (the ceilings were unified, not kept
  independent), so a doppler and trajectory slot exists for every object slot. `MAX_SPEAKERS` is unchanged. The
  project version stays 0.5.0 under the pre-1.0 rule: SC-1 is a consumer ticket, not a SpatialCore milestone phase.
  All 32 objects have a colour (AndrewRahman/SpatialCore#31, SC-21): `getObjectColour (index)` in
  `<SpatialCore/UI/ObjectPalette.h>` is what the map and `ObjectPanel` use, and the first 12 colours are unchanged. The
  palette is fixed; there is no way to supply your own today. `ObjectPanel::setNumObjects` changes the object count at
  runtime (clamped to 0..`MAX_SOURCES`, the selection stays in range), and `setTrajectoryControlsVisible (false)` removes
  the DIR, TRAJECTORY and SPEED controls and gives their width to the position knobs; they are visible by default. More
  than 12 tabs wrap into rows when one row would be too narrow, which moves the knobs down: size the panel with
  `getTabAreaHeight (width)` plus 90 px, again after each `setNumObjects`, and then call `updateButtonColours()` so new
  tabs get their colours.

## What to Keep vs Replace

| Keep from SpatialCore | Replace with Your DSP |
|----------------------|----------------------|
| Output format detection & bus negotiation | Your effect engine |
| Algorithm selection & dispatch | Your per-object processing |
| HRTF profile loading & convolution (one call: `setHRTFProfile`) | Your modulation/feedback/filters |
| Speaker layout activation | Your tempo sync / timing |
| ADM-OSC receive/send | Your effect-specific parameters |
| Trajectory animation | Your UI controls (right panel, bottom panel) |
| Spatial map component | |
| LookAndFeel & shared widgets | |
| Soft clipper & output limiter | |

## Naming Convention

All SML plugins follow this naming:
- **Repository:** `OpenSpatial{Effect}` (e.g., `OpenSpatialChorus`)
- **Plugin name:** `OpenSpatial{Effect}` (shown in DAW)
- **Plugin code:** Unique 4-char code (e.g., `OsCh` for Chorus)
- **Manufacturer code:** `SMLb` (Spatial Media Lab)

## Testing

Use Catch2 for unit tests:
```cmake
# In CMakeLists.txt
FetchContent_Declare(Catch2 GIT_REPOSITORY https://github.com/catchorg/Catch2.git GIT_TAG v3.7.1)
FetchContent_MakeAvailable(Catch2)

add_executable(YourPluginTests tests/YourTests.cpp)
target_link_libraries(YourPluginTests PRIVATE Catch2::Catch2WithMain SpatialCore)
```

SpatialCore's own tests are two executables, `SpatialCoreTests` and `SpatialCoreUITests` (the only one that links `SpatialCoreUI`). Which of them to run when (no test run for a doc-only change, the light tier while iterating, the full Release `ctest` before merging to `main`, the full tier before a release) is written once, in the README's "Local test gate" (P7-D01, 2026-10-25). CI runs only when started by hand (`workflow_dispatch`, since PR #46): `macos-gate` (the Debug and Release parts of the full tier, plus the consumer harness), `linux-tests` (the Release suite on Ubuntu; the allocation-trap cases skip there), `windows-build` (an MSVC build, no test run) and `coverage`, plus `realtime-nightly` when the `realtime` input is ticked; no push, tag or pull request starts it. In your own tests, assert `engine.getUnsuppliedGainsBlockCount() == 0` after rendering your real configurations.

## Preset System

Follow the OpenSpatialDelay pattern:
- Store presets at `~/Library/Audio/Presets/OpenSpatial{Effect}/`
- Use `PresetData` struct with JSON serialization
- Factory presets in C++ source, installed via build-time CLI tool
- User presets in `User/` subfolder, never overwritten

### PresetBrowser contract

`spatialcore::PresetBrowser` (`<SpatialCore/UI/PresetBrowser.h>`, in `SpatialCoreUI`) is menu chrome only (SpatialCore#13, 2026-10-25). It shows a category and preset popup built from a list you give it, tells you which entry the user picked, and owns a `PresetSaveOverlay` that asks for a name. It stores no presets and keeps no state, so it has no state format, no save or load hook and no versioning: where presets live, how they are written and read, and how an old preset file is upgraded are your plugin's. OpenSpatialPanner's position presets will share a state format through SpatialCore in ROADMAP Phase 11 (SpatialCore#2), built on this contract. The header comments are the full statement; this section is the summary.

| You supply | You get back |
|------------|--------------|
| A `std::vector<PresetBrowser::Entry>` (`category`, `name`, `originalIndex`, `isFactory`) | `onSelect (originalIndex)` once, after the user picks an entry, and nothing if the menu is dismissed |
| The `originalIndex` of the active preset, or a value no entry uses | That entry ticked, or no entry ticked |
| A target component and a look-and-feel | The menu, opened below the component |
| `getSaveOverlay().onSave` and a call to `getSaveOverlay().show (currentName, editor)` | `onSave (name)` with the trimmed, non-empty name after Save or Return, and nothing on Cancel, Escape or a click outside |

**Rules for the entry list**

- Group entries by category. A category split across the list shows up twice.
- Put factory entries before user entries within a category. A separator is drawn before the first user entry only when a factory entry comes before it in that category.
- Give every entry a non-empty category. An entry with an empty category is not shown.
- Make `originalIndex` unique and 0 or more. The popup item ID is `originalIndex + 1`, and JUCE reserves 0 for "nothing picked" (an index of -1 asserts in Debug).

A "User" submenu is always shown, with one disabled "(empty)" item when no entry has the category `User`.

**Threading and lifetime**

- Message thread only. Never call it from `processBlock`.
- `showMenu` returns at once, and `onSelect` runs later on the message thread.
- The open menu keeps only a copy of `onSelect` and does not watch your editor for deletion. Capture a `juce::Component::SafePointer` to the editor in `onSelect` (or call `juce::PopupMenu::dismissAllActiveMenus()` in the editor's destructor), and keep the `PresetBrowser` as a member of the editor.
- The overlay checks only for an empty name and writes nothing. Clean the name (strip path separators and characters your file system rejects) before you use it in a file path.

```cpp
class YourEditor : public juce::AudioProcessorEditor
{
    spatialcore::PresetBrowser presetBrowser;
    juce::TextButton presetButton { "Presets" }, saveButton { "Save" };

    // currentPresetIndex, currentPresetName, loadPreset() and savePresetAs()
    // are your plugin's own; SpatialCore knows nothing about them.

    void wirePresets()
    {
        presetButton.onClick = [this]
        {
            // Your own preset list, already sorted by category, factory first.
            std::vector<spatialcore::PresetBrowser::Entry> entries;
            // ... fill entries ...

            presetBrowser.showMenu (entries, currentPresetIndex, presetButton, getLookAndFeel(),
                                    [safe = juce::Component::SafePointer<YourEditor> (this)] (int index)
                                    {
                                        if (safe != nullptr)
                                            safe->loadPreset (index);
                                    });
        };

        // onSave may capture this: the overlay is owned by the editor's PresetBrowser and closes with it.
        presetBrowser.getSaveOverlay().onSave = [this] (const juce::String& name) { savePresetAs (name); };

        saveButton.onClick = [this]
        {
            presetBrowser.getSaveOverlay().show (currentPresetName, this);
        };
    }
};
```
