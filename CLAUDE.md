# SpatialCore — Project Context for Claude

## Identity
- **Library:** SpatialCore — the shared spatial audio rendering engine for the Spatial Media Library
- **Organization:** Spatial Media Lab (spatialmedialab.org)
- **What it does:** Takes audio objects with 3D positions and renders them to any output format (binaural, stereo, surround, Ambisonics) via 8 spatialization algorithms
- **License:** GPL-3.0 (open source, not sold, no commercial licence)
- **GitHub:** `https://github.com/AndrewRahman/SpatialCore` — the development remote, and the URL to clone or submodule today. `Spatial-Media-Lab/SpatialCore` is the post-proof destination and **does not resolve yet** (DR-18); do not substitute it. See `docs/integration-guide.md` "Remote topology".

## Origin
SpatialCore was extracted from OpenSpatialDelay v1.0, where 68% of the codebase was marked as reusable spatial audio infrastructure. The extraction separated framework code (algorithms, HRTF, I/O, OSC, trajectories, UI) from delay-specific code (delay line, pitch shift, feedback, wobble).

## Architecture

### Core Components
| Component | Headers | Description |
|-----------|---------|-------------|
| Algorithms | `Algorithms/*.h` | 8 spatialization algorithms: ConstantPower, VBAP, VBIP, KNN, DBAP, MDAP, Ambisonics, DirectBinaural. `AllAlgorithms.h`'s `AllAlgorithmTypes` list is the source of truth for the count |
| Binaural | `Binaural/*.h` | SharedFFTCache (process-global FFT singleton, one FFT per order kept for the life of the process, deliberately, D-08), HRTFDatabase (SOFA/libmysofa; `loadFromBinaryData` reads the embedded profile set `SpatialCoreHRTFData`), `HRTFProfile.h` (the profile table, indices 0-5, 0 = Simple), `HRTFProfileResolver` (shared folder, then embedded copy, then a reported error), PartitionedConvolver (FFT overlap-save), BinauralRenderer (one per-source convolver pair per object slot, `MAX_SOURCES` = 32) |
| Engine | `Engine/RenderEngine.h` | `RenderEngine` — the consumer-facing render facade. Owns the 5 render paths (direct-binaural HRTF, simple binaural Woodworth, stereo variants, Ambisonics HOA, discrete surround), the glitch-free three-slot output-format layout handoff, the double-buffered HRTF-renderer swap, an Ambisonics output stream that is plain AmbiX SN3D (evalSH x signal x distance and tap gains; no near-field filter and no max-rE, SpatialCore#32), engine-owned HRTF profile switching (`setHRTFProfile`, an engine-owned background loader, a lock-free status) with the opt-in `engineSelectsHRTF` flag, a Simple-path cue bank (rear, up and down filter branches ahead of the Woodworth gains), a per-block layout snapshot with opt-in dispatch derivation (`engineDerivesDispatch`, SC-16) and an opt-in click-free format-switch fade (`engineFadesFormatSwitch`, SC-20), and (opt-in, SC-13) per-object gain computation via `RenderBlockContext::engineComputesGains`; with that flag off, `getUnsuppliedGainsBlockCount()` (INTG-02) counts blocks whose active objects all arrive with zero gains on the rendered path |
| Core | `Core/SpatialMath.h` | `softClip()`, `outputLimiter()` (tanh soft ceiling), `distanceAttenuation()`, `distanceToMetres()` (distance is 0..1 everywhere; 1.0 = 10 m for doppler and the map labels, SpatialCore#16), plus the shared position/gain types in `Core/Types.h` |
| I/O | `IO/*.h` | OutputFormatRegistry (23 formats), SpeakerLayout (15 ITU-R layouts), AmbisonicsCodec (SH eval, decode matrices) |
| OSC | `OSC/*.h` | ADM-OSC Receive (parse /adm/obj/N/): type-checks every argument, rejects non-finite values, clamps position ranges (an overflowing `/xyz` keeps its direction), and reports a position message with no arguments as a query (`ADMPositionQuery`, its own header) through `Listener::admPositionQueried`. Object parameters (`/doppler`, `/pitch`, `/speed`) and `/osd/global/*` values arrive finite but unbounded, so the consumer range-limits them. ADM-OSC Send keeps its own 30 Hz clock in `tick` (any timer of 30 Hz or more gives 30 Hz), stays silent while objects are still, skips a non-finite position without losing the object, sends an object's first position and every enabled object on connect and re-enable, and answers queries with `queueReply`, sent to its configured destination; `connect` and `disconnect` both drop replies still queued |
| Trajectory | `Trajectory/*.h` | 13 shapes, origin-point architecture, forward/reverse. The final positions (`getFinalAz`, `getFinalEl`, `getFinalDist`) are lock-free `std::atomic<float>`, written once per value by `tick()` and readable from any thread (RTSF-02, SpatialCore#18). `DopplerVelocity` turns motion into semitones and `DopplerResampler` applies them to each object's mono buffer before `renderBlock` (consumer-side, a moving 24-tap sinc delay line, fixed latency 40 ms + 12 samples, SpatialCore#17) |
| UI | `UI/*.h` | `<SpatialCore/SpatialCoreUI.h>` includes every UI header (D-02); SpatialMapComponent (loads its own embedded JetBrains Mono, so it renders SML fonts under any look-and-feel), SMLLookAndFeel (loads its seven typefaces per instance, so a consumer creates one and shares it across editors, D-12), ReverseSlider, IndicatorToggle, StyledButton. `ObjectPalette.h` is the one place the 32 object colours are written (1-12 never change; the literals are the contract, SC-21); `ObjectPanel::setNumObjects` changes the object count at runtime, `setTrajectoryControlsVisible (false)` takes the trajectory cluster out of the layout, and more than 12 tabs wrap into rows when one row is too narrow (`getTabAreaHeight`); `RotateAllControl` reports a scene rotation the consumer applies with `SceneRotationGesture` (`Core/SceneRotation.h`); `SpatialMapComponent::setLevelMeter` draws the levels of an `ObjectLevelMeter` (`Core/`, lock-free, fed by the audio thread) |

### Key Interfaces

**`RenderEngine` — the consumer-facing render surface.** A consumer plugin drives
rendering through this facade only:
```cpp
class RenderEngine {
public:
    void prepare(double sampleRate, int maxBlockSize);
    void renderBlock(const RenderSources& sources,
                      const RenderBlockContext& blockCtx,
                      float* const* outChannels, int numOutCh);
    void setOutputFormat(OutputFormat format);
    // ...
};
```
`RenderBlockContext::engineComputesGains` (default `false`, SC-13) is the opt-in flag
that lets `RenderEngine` compute `objChannelGains`/`objGains` internally instead of
requiring the consumer to precompute them. With the flag `false`, a block whose active objects
all arrive with zero gains on the rendered path is counted by
`RenderEngine::getUnsuppliedGainsBlockCount()` and asserts once in Debug; Release only counts
(INTG-02, D-05, D-06; see docs/integration-guide.md "Set these flags"). SC-18 part 2: on a stereo-variant block the
same flag also makes the engine fill `objGainL`, `objGainR` and `stereoMode` (the five
stereo modes, scaled by the block's distance gain); with the flag `false` the consumer still
supplies them. The stereo math lives in the engine (`computeStereoModeGains`), not in a
`SpatializationAlgorithm`.

`RenderEngine::setAlgorithmIndex (int)` / `getAlgorithmIndex()` (SC-18) select the speaker
algorithm that computes `objChannelGains` when `engineComputesGains` is set. The index map is
OpenSpatialDelay's 12-entry saved-preset map (`kAlgorithmIndexAmbisonics` 0, `...ConstantPower` 1,
`...DBAP` 2, `...KNN` 3, `...MDAP` 4, `...VBAP` 5, `...VBIP` 6, then the stereo modes 7..11; never
renumber). The default is VBAP, so a consumer that never calls it renders as before. The setter is
lock-free (one relaxed atomic store, clamped) and the engine reads it once per block. On the Stereo
format indices 7..11 select Equal Power, Stereo VBAP, XY Pair, MS Encode and Blumlein (a speaker
index renders as Equal Power there); on a speaker layout a stereo index renders as VBAP.

`RenderBlockContext::engineFadesFormatSwitch` (default `false`, SC-20, SpatialCore#27) makes an
output-format switch click-free. A block that sees a newly published layout renders once more
with the layout the engine already holds and fades its output linearly to zero (last sample
exactly 0); the next block takes the newest published layout, starts every render path's gain
interpolation at that block's own targets and fades in from zero (first sample exactly 0). The
new format is heard one block later and a switch costs a two-block dip (about 21 ms at 512
samples / 48 kHz); several `setOutputFormat()` calls between two blocks give one fade-out and
one fade-in, of the last format. The first block after `prepare()` never fades, and
`getBlockLayout()` reports the layout the block actually rendered (the held one during the
fade-out block). Only the channels the block's path writes are faded. One
reader-side `TripleBufferIndex::hasFresh()` load per block decides the block, and a publish
landing after that load is faded in by the following blocks rather than acquired unfaded
(SC-20 publish-after-check race, OSP Phase 3 review WR-04); wait-free, no allocation, lock or
logging. It is opt-in, so a consumer that does not set it renders byte-for-byte as
before. A consumer that wants the fade should also avoid republishing the format that is
already active (each publish costs a dip).

`RenderBlockContext::engineAppliesAirAbsorption` (default `false`, DIST-02, SpatialCore#5) runs one
`AirAbsorption` filter (`Core/AirAbsorption.h`) per object slot ahead of the render path, so an object
loses high frequencies as `objects[t].distance` (normalised, not metres) grows. The curve is
OpenSpatialDelay's (`fc = 20000 * exp (-3.1 d^2)`, clamped to 500 Hz, second-order Butterworth), except
that it opens to exactly transparent at distance 0. The filtered signal goes to engine-owned scratch,
the consumer's buffers are only read, and every path hears each object filtered once. The cutoff glide
is counted in samples (time constant 23.9 ms), and switching the flag on or off glides too: the stage
stops about 0.25 s after the flag goes off. While the stage runs, an oversized block is rendered in
pieces on every path, not only the HRTF one (D-11). With the flag never set the output is byte for byte
as before.

`RenderBlockContext::engineDerivesDispatch` (default `false`, SC-16) is the opt-in flag
that lets `RenderEngine` derive its own dispatch from the layout it renders against.
`renderBlock()` acquires the engine's layout once per block; when the flag is set it
overwrites five fields of the context from that snapshot's format — `activeFormat`,
`isStereoVariant`, `isBinaural`, `isAmbiOutput` and `ambiOrder` — and the consumer's
values for them are ignored. `useHRTF` and `sampleRate` stay consumer-supplied (and `stereoMode`,
`objGainL` and `objGainR` too, unless `engineComputesGains` fills them on a stereo-variant block). Set it (together with `engineComputesGains`) instead
of deriving the dispatch flags from your own format state: a consumer that keeps its own
copy of the format can read a different switch than the engine's layout holds, which
pairs one format's dispatch with another format's layout and renders a torn, silent
block when a format switch lands mid-block. With the flag left `false` the consumer's
flags are honoured verbatim, so existing consumers are unaffected.

`RenderBlockContext::engineComputesDistance` (default `false`, DIST-01, SpatialCore#4) makes the engine
compute each object's distance gain from `objects[t].distance` and `RenderSources::distanceCurve[t]`
(`DistanceCurve` in `Core/DistanceCurves.h`: `Inverse` 0, `InverseSquare` 1, `Linear` 2, `Exponential` 3;
persisted by consumers, never renumber) and ignore `distGainPerSample`. The gain ramps linearly across the
block. `Inverse`, the default, is `distanceAttenuation()` bit for bit. Set it with `engineComputesGains`:
the Simple binaural and stereo-variant gain arrays carry the distance, so consumer-supplied arrays are used
as they are. With the flag `false` the output is byte-for-byte as before and the curves are not read.

**HRTF profile switching (DATA-01).** `RenderEngine::setHRTFProfile (int profileIndex)` is the one
call a consumer makes to change profile (0 = Simple, 1-5 the SOFA profiles of `HRTFProfile.h`). It is
message-thread-only and returns at once. An engine-owned worker loads the profile into the renderer the
audio thread is not using, the audio thread claims it at a block boundary and crossfades, and the latest
request wins. A failed request (unknown index, file nowhere to be found) keeps the current profile playing
and is reported by `getHRTFProfileStatus()` (lock-free, any thread, returns an `HRTFProfileStatus`);
turn it into text on the message thread with the free function
`spatialcore::describeHRTFProfileStatus (status)`. Requests made before the first `prepare()` are held.
`waitForHRTFProfileIdle (int timeoutMs)` and `setSharedHRTFFolderForTesting (const juce::File&)` exist
for tests. `RenderBlockContext::engineSelectsHRTF` (default `false`, D-15) lets the engine choose the
binaural path from its own active renderer and blend Simple and HRTF during a switch, so profile 0 fades
like any other; the consumer's `useHRTF` is ignored. On a binaural, non-stereo-variant block the flag fills
`objGains` itself, which the Woodworth path needs during an HRTF fade, so that case is safe on its own. Still
set it together with `engineComputesGains`: `objChannelGains` for every non-binaural format stay yours
unless the engine computes them. Do not mix `setHRTFProfile`
with `swapActiveRenderer` / `getPrepareRendererIndex` / `getBinauralRenderer` loads on one engine; those
remain only as the legacy escape hatch until the next major version (D-09). Its thread contract: `getPrepareRendererIndex()`
and `swapActiveRenderer()` are message-thread only, and a mutation (load, unload, `setProfile`) is allowed only on the prepare renderer, only
once `RenderEngine::isPrepareRendererFree()` is true (false from `swapActiveRenderer()` until a block has completed that saw the swap and any crossfade it started has ended, so it turns true after one block on a path that does not use the HRTF renderers; do not wait on `isRendererCrossfadeActive()` alone, it reads false before the first block as well as after the fade; with no blocks running it stays false and a load is safe, but the first binaural block after the host resumes fades from the renderer you reloaded and is counted), and never on the audio thread. A call that breaks it still runs, and is counted:
`getLegacyRouteWrongThreadCount()` for a swap or prepare-index call made on the render thread while another thread is the writer, and
`HRTFDatabase::getMutationWhileInUseCount()` (with `isInUseByAudioThread()`) for a mutation of a renderer the audio thread is using, or of the renderer a swap just replaced before the next block (counted when that block starts the crossfade from it, not when the load runs). Debug builds also assert on a mutation of a marked renderer. The Simple path (profile 0) is no longer spectrally flat: it
applies a position-blended rear head-shadow and up/down pinna cue bank (`Core/SimpleBinauralCues.h`)
before the Woodworth gains, and the ear-level front half is bit-identical to before (BUG-01, D-02).

**`SpatializationAlgorithm` — engine-internal.** Not a consumer-facing interface;
reached only through `RenderEngine`, never dispatched directly by a consumer:
```cpp
// Abstract base — all algorithms implement this
class SpatializationAlgorithm {
    virtual void computeGains(const SourcePosition& source,
                              const LayoutContext& ctx,
                              float* outputGains, int numSpeakers) const = 0;
    virtual bool supportsBinauralDirect() const { return false; }
    virtual bool supportsSurround() const { return true; }
    virtual bool supportsSHDomain() const { return false; }
    virtual juce::String getName() const = 0;
};
```

### Design Principles
- **Lock-free audio path:** No malloc, locks, or logging in any function called from processBlock
- **Plain AmbiX output stream (SpatialCore#32):** the Ambisonics output-format stream is evalSH x signal x the block's distance gain x tap fade, with no near-field filter and no max-rE, because IEM-style decoders add their own max-rE and a second one degrades the image. max-rE lives only where SpatialCore itself decodes (`AmbisonicsAlgorithm`, `AmbisonicsCodec::applyMaxREWeights`, `[ambi-pin]`)
- **Stateless algorithms:** All computation state in context structs, algorithms are pure functions
- **Three-slot wait-free layout handoff (SC-16):** `RenderEngine` keeps three `LayoutState` slots and a `TripleBufferIndex` that decides which slot each thread may touch. The audio thread's slot is never written, so any number of back-to-back `setOutputFormat()` calls between blocks is safe and the next block renders the last one. `setOutputFormat()` is single-writer, message-thread-only and allocating. `getActiveLayout()` / `getActiveOutputFormat()` are the writer-thread view (the most recently published slot) and must not be called from the audio thread: a call made on the render thread while a different thread is the writer is counted (`getWriterViewOnRenderThreadCount()`) and asserts in debug builds (SC-17). The audio thread acquires its layout once per block inside `renderBlock()`, and **audio-thread code reads it through `getBlockLayout()` after `renderBlock()`** (SC-17, SpatialCore#24): it returns the snapshot that block rendered with and never acquires a newer one, so a channel map chosen from it cannot tear against the samples. **Migration:** OpenSpatialDelay must replace its `processBlock()` call to `getActiveLayout()` with `getBlockLayout()` before bumping its SpatialCore pin past `ab60c25`
- **Profile loader and mailbox (DATA-01):** with `setHRTFProfile` the audio thread is the only writer of the active renderer index. The loader thread writes only a renderer the audio thread is not using, and hands it over through a one-slot atomic mailbox that the audio thread claims at the top of a block. No lock, allocation or file access is ever on the audio side of this handoff (no audio-side buffer is ever grown: a host block longer than the prepared size is rendered in full, in pieces of at most the prepared size, and counted by `getOversizedBlockCount()`, D-11; `BinauralRenderer`'s scratch guards skip the call (`renderSourceBuffers` outputs silence for that call and advances no state, `updateSourceHRIR` keeps the previous HRIR) and count through `getScratchTooSmallCount()`, and assert in Debug only, D-03, D-04). The SOFA load (up to 36 MB built in, up to 256 MB from the shared folder) runs on the loader only
- **Realtime-safety proof (Phase 5):** `[rt]` runs `RenderEngine::renderBlock` under a test-only trap that counts allocations, frees and pthread locks on one thread, after a canary proves the trap sees (macOS, any build type without a sanitizer; the HRIR-lookup cases assert allocations in Release only; every other platform skips), and `[rt][rule]` freezes the inventory of locks and blocking calls outside UI code. `build-tsan` (RelWithDebInfo, `-fsanitize=thread`) runs the `[tsan]` subset and the whole suite, and `SpatialCoreUITests`, with zero ThreadSanitizer warnings. The `build-tsan` part belongs to the full tier, run only when preparing a release (or by choice after a large change to audio-thread code), not at every phase end and not on a timer (user decision 2026-10-24, P7-D01); the 20-second `[rt]` trap runs in the Release `ctest` before every merge or push to `main` (README "Local test gate" and "Realtime-safety check", which says why). Proved on macOS (Apple Silicon) only. On Linux the whole suite runs in CI but the allocation trap is macOS-only, so its 49 cases skip there; Windows is built in CI and its tests are not run (D-08). On Linux and Windows JUCE 9.0.0 selects its fallback FFT, whose `perform()` takes a `SpinLock` (`juce_FFT.cpp:115`), so instances sharing `SharedFFTCache` contend on one lock on the audio thread there; macOS vDSP takes none. OpenSpatialDelay's first release (its first release tag, read in its git history 2026-10-24) already ships the same cache design in its Windows build, so the migration adds no new exposure; it is not fixed in v1 and the contention was not measured. `realtime-nightly` runs the check in CI on a manual run only (it has no schedule). No claim covers a real DAW
- **Sample-based crossfades:** the convolver HRIR transition is counted in samples from `Binaural/TransitionTiming.h`, never in host blocks: warm-up `max(irLen, 5.333 ms)`, then a 21.333 ms correlation-compensated crossfade (`g = 1/sqrt(a²+b²+2ρab)`, ρ of the two time-aligned IRs, Spatial-Media-Lab/OpenSpatialDelay#234 O212; never go back to block counting or to a fixed equal-power law, which bumps +3 dB between coherent HRIRs), and `BinauralRenderer` mirrors that window for the ITD (512-sample ring, per-ear onset shift); the renderer crossfade lasts `max(8 blocks, RenderEngine::kMinRendererXfadeSamples = 4096)` samples, fixed when the fade starts, so a 32-sample host block still gets at least 85 ms at 48 kHz
- **Per-source HRTF:** one independent PartitionedConvolver pair per object slot (`MAX_SOURCES` = 32) for direct binaural rendering
- **Self-calibrating normalization:** `targetRMS = 1/sqrt(irLen)` ensures consistent levels across HRTF profiles
- **Facade boundary (SC-13):** consumers drive rendering through `RenderEngine` and do not dispatch algorithms or build `LayoutContext`s themselves — including the stereo-variant gains (`objGainL`/`objGainR`/`stereoMode`), which the engine computes itself when `engineComputesGains` is set (SC-18 part 2); with the flag false the consumer supplies them

## Build System
- **Framework:** JUCE 9.0.0, C++17, CMake 3.22+
- **Dependencies:** libmysofa v1.3.5 (FetchContent; a consumer that already provides a `mysofa-static` target, as OpenSpatialDelay does with its own v1.3.2 pin, keeps its own copy; under CMake 4 such a consumer configures with `-DCMAKE_POLICY_VERSION_MINIMUM=3.5`), zlib (system on macOS and Linux; Windows has none, so a Windows build supplies it: CI uses vcpkg `zlib:x64-windows-static-md` and names `zs.lib` through `ZLIB_LIBRARY`)
- **HRTF data:** the 5 Git-LFS-tracked SOFA files are embedded at build time as BinaryData (`SpatialCoreHRTFData`, linked privately into `SpatialCore`), so a consumer that links SpatialCore needs no install step and no path. `SPATIALCORE_EMBED_ALL_HRTF` (default ON) embeds all five; OFF embeds only `mit_kemar_large_pinna.sofa` (profile 5) for the future installer (SUITE-01). A file with the same name as a built-in, placed in `/Library/Application Support/Spatial Media Lab/HRTF/` (macOS) or `%ProgramData%\Spatial Media Lab\HRTF\` (Windows, implemented but not verified), overrides that built-in at the next profile switch; no per-user folder is consulted and SpatialCore never creates or writes the folder. Configure stops with "git lfs pull" if an HRTF file is still an LFS pointer. The tests read the source-tree files through `SPATIALCORE_HRTF_DIR`. While OpenSpatialDelay still embeds its own `HRTFData` the two sets are both linked (about 2 x 58 MB) until its migration deletes its copy.
- **Tests:** Catch2 v3.7.1 via FetchContent. Two executables: `SpatialCoreTests` and `SpatialCoreUITests` (the only target that links `SpatialCoreUI`; its ctest names start with `ui:`). Tests run in tiers chosen by the moment (P7-D01, 2026-10-25): no test run for a doc-only or planning-only change, the light tier while iterating, the full Release `ctest` before merging or pushing to `main`, and the full tier only when preparing a release. README "Local test gate" is the one place the tiers and their commands are written; follow it, not a copy (P7-D01 replaces D-19's everyday-gate wording; D-18 and D-19's release-only items stand). `ctest --test-dir build-release` from the build root finds the tests too. `SPATIALCORE_BUILD_TESTS` defaults to ON in a top-level build and OFF when SpatialCore is consumed with `add_subdirectory`. CI (`.github/workflows/ci.yml`) runs five jobs: `macos-gate` (the Debug and Release parts of the full tier on macos-26, plus the consumer harness), `linux-tests` (Release suite on Ubuntu 24.04; the allocation-trap cases skip), `windows-build` (MSVC build of every target, no test run, D-08) and `coverage`, plus `realtime-nightly` (the realtime-safety check) when its `realtime` input is ticked. Since PR #46 (2026-10-25) the workflow's only trigger is `workflow_dispatch`: it runs only when started by hand, never on a branch push, tag push, pull request or schedule, so finishing a GSD phase never runs it, and a manual run waits for the user's go-ahead (D-20, amended 2026-10-25). Coverage: `SPATIALCORE_ENABLE_COVERAGE` (default OFF, top-level Clang or AppleClang only) and `scripts/coverage.sh` build the git-ignored `build-cov/` tree and report the engine and the UI separately; the engine must stay at or above the line-coverage target in `scripts/coverage-targets.json` (93%, CI measured 94.19% on 2026-10-17, run 39074814315), the UI figure (25.89%) is reported and is not a rule. A third tree, `build-tsan` (git-ignored, RelWithDebInfo, ThreadSanitizer), and the `[rt]` trap pass make up the realtime-safety check, part of the full tier (the `[rt]` trap alone also runs in the Release `ctest` before `main`). `main` has no branch protection yet (decision 2026-10-24): it is pushed to directly, so the Release `ctest` is the only check before a push; no push to `main` or any other branch starts a GitHub build, and a manual run waits for the user's go-ahead
- **Demo:** `SpatialCoreDemo` (in `examples/`) sits behind `SPATIALCORE_BUILD_EXAMPLES` (default OFF, top-level builds only). It is the worked example of wiring ADM-OSC, trajectories and the map into `RenderEngine`, with `--screenshots <dir>` and `--selftest` modes

## Versioning
Semantic versioning: `vMAJOR.MINOR.PATCH`. **Pre-1.0 today (`0.5.0`):** SpatialCore is in no public release yet, so it stays `0.x` (the minor tracks the milestone phase; breaking changes are allowed between minors) and becomes `1.0.0` when OpenSpatialDelay ships a release built on it, which is OpenSpatialDelay 2.0.0. From 1.0.0 on:
- Major: Breaking API changes (new virtual methods, removed functions)
- Minor: New features (new algorithm, output format, UI widget)
- Patch: Bug fixes

## Consumer Plugins
Plugins link SpatialCore as a git submodule and a CMake subdirectory. `add_subdirectory(SpatialCore)` exposes two link targets: `SpatialCore` (DSP) and `SpatialCoreUI` (shared spatial map + SML look-and-feel + font BinaryData).
```cmake
add_subdirectory(SpatialCore)
target_link_libraries(MyPlugin PRIVATE SpatialCore SpatialCoreUI)
```
A consumer includes `<SpatialCore/SpatialCore.h>` and, when it links SpatialCoreUI, `<SpatialCore/SpatialCoreUI.h>` (D-02; the individual headers still work). `examples/harness/` is the worked reference: a throwaway consumer built from a real submodule of the GitHub remote at a pushed commit, run by `macos-gate` in a manual CI run (`examples/harness/scripts/build-consumer.sh <commit>`). Never apply `-ffast-math` globally before `add_subdirectory(SpatialCore)` (a compile error on purpose); apply it to the consumer's own targets only.
A SpatialCore change reaches a consumer only after: commit + push here, then bump the consumer's submodule pointer (`git add SpatialCore && git commit` in the consumer). Work a consumer must do is handed over as an issue in the consumer's repo, never as edits from here, and its "Done when" asks for the light tier unless the handoff is release prep (P7-D02; README "Updating SpatialCore in a consumer"). Consumers today: OpenSpatialDelay (live) and OpenSpatialPanner (next).

## Skills
15 JUCE/DSP skills are available at project level in `.claude/skills/` — they load automatically in this repo.

## Critical Rules
- NEVER allocate memory in any function called from processBlock
- NEVER modify the SpatializationAlgorithm interface without bumping the major version
- ALWAYS maintain backward compatibility with existing plugins when adding features
- ALWAYS run the full test suite before tagging a release
- HRTF profiles are embedded BinaryData built from the Git-LFS `.sofa` files in `HRTF/`. Adding or removing one means editing `kHRTFProfiles` in `Binaural/HRTFProfile.h` and the source list in the top-level `CMakeLists.txt`. Profile indices are persisted in consumers' saved sessions and are NEVER renumbered, and a display name never changes (D-07)
- Adding a spatialization algorithm means editing `AllAlgorithmTypes` in `Algorithms/AllAlgorithms.h`, not just adding an `#include`. That type list is the single source of truth for `NUM_ALGORITHMS` — the count is derived from it, so a header that is included but not listed compiles fine and is silently uncounted. Adding to the list moves the count and deliberately fails the build until every doc surface named in the `static_assert` message is updated with it (D-04)
